// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "engine.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <sched.h>
#include <unistd.h>
#include <utility>

#include "arrival.h"
#include "ops.h"
#include "protocol.h"
#include "thread.h"
#include "util.h"

void bindToNode(int node)
{
    // cpulist looks like "0-63,128-191"
    const std::string list = readLine("/sys/devices/system/node/node" + std::to_string(node) + "/cpulist");
    cpu_set_t set;
    CPU_ZERO(&set);
    for(const char* p = list.c_str(); *p;) {
        char* e;
        const long a = strtol(p, &e, 10), b = *e == '-' ? strtol(e + 1, &e, 10) : a;
        for(long c = a; c <= b && c < CPU_SETSIZE; c++)
            CPU_SET(c, &set);
        p = *e == ',' ? e + 1 : e + strlen(e);
    }
    if(CPU_COUNT(&set))
        sched_setaffinity(0, sizeof(set), &set);
}

// Empty if every sample of the buffer changed since it was stamped
static std::string missingDataProblem(const char* buf, size_t size, uint64_t stamp)
{
    const size_t unchanged = unchangedStamps(buf, size, stamp);
    if(unchanged == 0)
        return "";
    if(size < 8) // then the data can be equal to the stamp by chance
        return "these few bytes can't be told apart from missing data";
    return strf("the server reported success, but data is missing: %zu samples in the buffer didn't change", unchanged);
}

static void checkMulti(CURLMcode code, const char* what)
{
    if(code != CURLM_OK)
        throw Error(std::string("libcurl can't ") + what + ": " + curl_multi_strerror(code));
}

// ---- setting up ---------------------------------------------------------------------------------

Engine::Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma) :
    s3_(s3), cfg_(cfg), rdma_(rdma), transport_(rdma ? Transport::kRdma : Transport::kTcp), bufSize_(cfg.buffers.bufferSize())
{
    const BufferPlan& plan = cfg.buffers;
    for(int t = 0; t < plan.threads; t++) {
        auto w = std::make_unique<Worker>();
        w->multi.reset(curl_multi_init());
        if(!w->multi)
            throw Error("can't initialize libcurl");
        for(int c = 0; c < plan.concurrency; c++) {
            w->slots.push_back(std::make_unique<Slot>());
            w->slots.back()->index = size_t(t) * plan.concurrency + c;
        }
        w->slotsIn[size_t(SlotState::kIdle)] = w->slots.size();
        w->returned.reserve(w->slots.size());
        workers_.push_back(std::move(w));
    }
    // Faulting the pages in is most of the cost of registering them, so do that in parallel.
    startThreads([this](Worker& w) {
        for(const auto& s : w.slots)
            if(!stop_) {
                throwIfInterrupted();
                prepare(w, *s, true);
            }
    }).clear();
    throwFailure();
    // Measured on one NVMe drive: 8 to 32 threads read at full speed, 64 at little more than half of it.
    pool_ = std::make_unique<IoPool>(s3_, std::clamp<size_t>(slots(), 4, 16), stop_);
}

std::vector<std::jthread> Engine::startThreads(const std::function<void(Worker&)>& function)
{
    std::vector<std::jthread> threads;
    try {
        threads.reserve(workers_.size());
        for(auto& w : workers_)
            threads.push_back(startThread([this, &worker = *w, function] {
                try {
                    function(worker);
                }
                catch(...) {
                    fail(std::current_exception());
                }
            }));
    }
    catch(...) {
        fail(std::current_exception());
    }
    return threads;
}

// Makes what the slot is missing: everything at first, and later what was given up after a failure.
void Engine::prepare(Worker& w, Slot& s, bool buffer)
{
    if(!s.conn) {
        s.conn = std::make_unique<S3Conn>(s3_, s.index);
        w.slotOf[s.conn->handle()] = &s;
    }
    if(buffer && !s.buffer)
        s.buffer = std::make_unique<TransferBuffer>(bufSize_, rdma_);
}

void Engine::setTransport(Transport transport)
{
    if(transport == Transport::kRdma && !rdma_)
        throw Error("the engine has no RDMA: its buffers are not registered");
    transport_ = transport;
}

void Engine::fillBuffers()
{
    startThreads([this](Worker& w) {
        for(auto& s : w.slots)
            if(s->buffer)
                fillRandom(s->data(), bufSize_);
    }).clear();
    throwFailure();
}

bool Engine::hugePages() const
{
    return std::all_of(workers_.begin(), workers_.end(), [](const auto& w) {
        return std::all_of(w->slots.begin(), w->slots.end(), [](const auto& s) {
            return s->buffer && s->buffer->hugePages();
        });
    });
}

// ---- failures -----------------------------------------------------------------------------------

void Engine::fail(std::exception_ptr reason) noexcept
{
    const std::lock_guard lock(mutex_);
    if(!failure_)
        failure_ = std::move(reason);
    stop_ = true;
}

void Engine::throwFailure()
{
    std::exception_ptr failure;
    {
        const std::lock_guard lock(mutex_);
        failure = std::exchange(failure_, nullptr);
    }
    if(!failure)
        return;
    try {
        std::rethrow_exception(failure);
    }
    catch(const Error&) {
        throw;
    }
    catch(const std::bad_alloc&) {
        throw Error("not enough memory");
    }
    catch(const std::exception& e) {
        throw Error(e.what());
    }
    catch(...) {
        throw Error("unknown error");
    }
}

// ---- I/O threads --------------------------------------------------------------------------------

// Hands the slot to an I/O thread, until handleReturnedSlots() or shutDown() takes it back.
void Engine::submit(Worker& w, Slot& s, IoOperation operation)
{
    pool_->submit([this, &w, &s, operation, queued = now()](S3Conn& control) {
        const double start = now(), controlBefore = control.busySeconds();
        runIo(s, operation, control);
        const double end = now(), controlSeconds = control.busySeconds() - controlBefore;
        {
            const std::lock_guard lock(w.mutex);
            w.ioSeconds.queue += start - queued;
            w.ioSeconds.files += end - start - controlSeconds;
            w.ioSeconds.control += controlSeconds;
            w.returned.push_back(&s);
            w.slotReturned.notify_one();
        }
        // If this fails, the worker notices the slot a little later. The handle still exists, even if the run is over
        // by now, because the threads of the pool end before the workers are destroyed.
        (void)curl_multi_wakeup(w.multi.get());
    });
    enter(w, s, operation == IoOperation::kFill ? SlotState::kFilling : SlotState::kDraining);
}

void Engine::runIo(Slot& s, IoOperation operation, S3Conn& control) noexcept
{
    try {
        if(stop_)
            return;
        if(operation == IoOperation::kFill)
            source_->fill(s.task, s.data(), control);
        else
            source_->drain(s.task, s.data(), control);
    }
    catch(...) {
        fail(std::current_exception());
    }
}

// ---- worker threads -----------------------------------------------------------------------------

void Engine::work(Worker& w) noexcept
{
    try {
        for(auto& s : w.slots)
            begin(w, *s);
        while(w.slotsWithTask() > 0 && !stop_) {
            handleReturnedSlots(w);
            startDueRetries(w);
            if(!handleFinishedRequests(w))
                wait(w);
        }
    }
    catch(...) {
        fail(std::current_exception());
    }
    shutDown(w);
}

void Engine::handleReturnedSlots(Worker& w)
{
    for(size_t i = 0; i < w.slots.size(); i++) { // not more, because the network has to go on too
        Slot* s = nullptr;
        {
            const std::lock_guard lock(w.mutex);
            if(w.returned.empty())
                return;
            s = w.returned.front();
            w.returned.erase(w.returned.begin());
        }
        const bool filled = s->state == SlotState::kFilling;
        enter(w, *s, SlotState::kIdle);
        if(stop_) // then the buffer may be only half full
            return;
        if(filled)
            startRequest(w, *s);
        else
            taskDone(w, *s);
    }
}

void Engine::startDueRetries(Worker& w)
{
    if(w.count(SlotState::kBackoff) == 0)
        return;
    for(auto& s : w.slots)
        if(const double time = now(); s->state == SlotState::kBackoff && time >= s->retryAt) {
            w.backoffSeconds += time - s->backoffSince;
            startRequest(w, *s);
        }
}

bool Engine::handleFinishedRequests(Worker& w)
{
    int running = 0, left = 0;
    checkMulti(curl_multi_perform(w.multi.get(), &running), "transfer data");
    bool any = false;
    while(const CURLMsg* message = curl_multi_info_read(w.multi.get(), &left))
        if(message->msg == CURLMSG_DONE) {
            const CURLcode result = message->data.result; // requestDone() makes the message invalid
            requestDone(w, *w.slotOf.at(message->easy_handle), result);
            any = true;
        }
    return any;
}

void Engine::wait(Worker& w)
{
    double seconds = 0.05; // to look at stop_, and in case that a wakeup got lost
    if(w.count(SlotState::kBackoff) > 0)
        for(auto& s : w.slots)
            if(s->state == SlotState::kBackoff)
                seconds = std::clamp(s->retryAt - now(), 0.0, seconds);
    checkMulti(curl_multi_poll(w.multi.get(), nullptr, 0, int(seconds * 1000), nullptr), "wait for data");
}

// The end of every run. Normally all slots are idle by now. After a failure or Ctrl-C, this takes them all back:
// afterwards nothing uses the source any more, and no server can reach a buffer that is used again.
void Engine::shutDown(Worker& w) noexcept
{
    for(auto& s : w.slots)
        if(s->state == SlotState::kSending && curl_multi_remove_handle(w.multi.get(), s->conn->handle()) != CURLM_OK) {
            w.slotOf.erase(s->conn->handle());
            s->conn.reset(); // libcurl removes it here, whatever its state is
        }
    {
        std::unique_lock lock(w.mutex);
        w.slotReturned.wait(lock, [&w] { return w.returned.size() == w.slotsInIo(); });
        w.returned.clear();
    }
    for(auto& s : w.slots) {
        enter(w, *s, SlotState::kIdle);
        try {
            if(s->exposed)
                retireBuffer(*s);
        }
        catch(...) {
            fail(std::current_exception());
        }
    }
}

// ---- the way of a task --------------------------------------------------------------------------

void Engine::enter(Worker& w, Slot& s, SlotState state)
{
    w.slotsIn[size_t(s.state)]--;
    w.slotsIn[size_t(state)]++;
    s.state = state;
}

// Gives an idle slot its next task. Without one, it stays idle.
void Engine::begin(Worker& w, Slot& s)
{
    s.task = {};
    s.failures = 0;
    if(stop_)
        return;
    prepare(w, s, source_->usesBuffers());
    s.task.slot = s.index;
    if(!source_->next(s.task, s.data()))
        return;
    checkTask(s);
    if(source_->needsFill(s.task))
        submit(w, s, IoOperation::kFill);
    else
        startRequest(w, s);
}

// A source that asks for the impossible would overwrite other memory
void Engine::checkTask(const Slot& s) const
{
    const size_t space = s.buffer && s.task.transfer != Transfer::kNone ? bufSize_ : 0;
    if(s.task.len > space)
        throw Error(strf("%s of %zu bytes doesn't fit into the buffer of %zu bytes", s.task.req.method.c_str(),
            s.task.len, space));
}

Payload Engine::payloadFor(const Slot& s) const
{
    const Task& t = s.task;
    if(t.transfer == Transfer::kNone)
        return NoPayload{};
    if(transport_ == Transport::kRdma && t.len > 0) // there is nothing to move in an empty object
        return RdmaTransfer{s.buffer->token(t.len, s.conn->path().nic), t.len};
    if(t.transfer == Transfer::kUpload)
        return HttpUpload{s.data(), t.len};
    return HttpDownload{s.data(), t.len};
}

void Engine::startRequest(Worker& w, Slot& s)
{
    s.task.req.payload = payloadFor(s);
    const bool rdma = std::holds_alternative<RdmaTransfer>(s.task.req.payload);
    if(rdma && s.task.transfer == Transfer::kDownload)
        s.stamp = stampBuffer(s.data(), s.task.len);

    CURL* const easy = s.conn->start(s.task.req);
    checkMulti(curl_multi_add_handle(w.multi.get(), easy), "start a request");
    s.exposed = rdma;
    enter(w, s, SlotState::kSending);
}

void Engine::requestDone(Worker& w, Slot& s, CURLcode result)
{
    checkMulti(curl_multi_remove_handle(w.multi.get(), s.conn->handle()), "end a request");
    enter(w, s, SlotState::kIdle);
    const S3Response r = s.conn->finish(result);
    w.dataSeconds += r.seconds;
    const bool rdma = std::holds_alternative<RdmaTransfer>(s.task.req.payload);

    std::string problem = payloadProblem(s.task.req, r);
    if(problem.empty() && rdma && s.task.transfer == Transfer::kDownload)
        problem = missingDataProblem(s.data(), s.task.len, s.stamp);
    if(cfg_.verbose && s.task.transfer != Transfer::kNone)
        logRequest(s, r);
    if(!problem.empty()) {
        const S3Request& q = s.task.req;
        const std::string range = s.task.len ?
            strf(" (offset %llu, %zu bytes)", (unsigned long long)s.task.offset, s.task.len) : "";
        problem = q.method + " s3://" + q.bucket + "/" + q.key + range + ": " + problem;
        s.failures++;
        if(s.failures < s.task.attempts && retryable(r, rdma))
            return retry(w, s, problem);
        if(!source_->tolerate(s.task, r, problem))
            throw Error(problem);
        if(s.exposed)
            retireBuffer(s);
        return begin(w, s);
    }

    s.exposed = false; // the server says that it is done, and all of the data is there
    switch(source_->finish(s.task, r, s.data())) {
        case FinishAction::kDrain: return submit(w, s, IoOperation::kDrain);
        case FinishAction::kComplete: return taskDone(w, s);
    }
}

void Engine::retry(Worker& w, Slot& s, const std::string& problem)
{
    if(s.exposed)
        replaceBuffer(s);
    {
        const std::lock_guard lock(mutex_);
        retries_.requests += s.failures == 1;
        retries_.retries++;
        if(retries_.reasons.size() < 20)
            retries_.reasons.push_back(problem);
    }
    if(cfg_.verbose)
        fprintf(stderr, "retrying %s\n", problem.c_str());
    s.backoffSince = now();
    s.retryAt = s.backoffSince + cfg_.retryDelay(s.failures);
    enter(w, s, SlotState::kBackoff);
}

// The server may still use the buffer, see buffer.h. If the slot needs another one, prepare() makes it.
void Engine::retireBuffer(Slot& s)
{
    s.exposed = false;
    TransferBuffer::retire(std::move(s.buffer));
}

void Engine::replaceBuffer(Slot& s)
{
    // While the old registration still exists, so that the new one can't get the same key
    auto fresh = std::make_unique<TransferBuffer>(bufSize_, rdma_);
    if(s.task.transfer == Transfer::kUpload)
        memcpy(fresh->data(), s.data(), s.task.len);
    retireBuffer(s);
    s.buffer = std::move(fresh);
}

void Engine::taskDone(Worker& w, Slot& s)
{
    w.bytes += s.task.len;
    begin(w, s);
}

void Engine::logRequest(const Slot& s, const S3Response& r)
{
    const S3Request& q = s.task.req;
    std::string out = strf("%s %s part %u: HTTP %ld from %s, %s in %.2f ms", q.method.c_str(), q.key.c_str(),
        s.task.part + 1, r.status, r.serverIp.c_str(), humanBytes(s.task.len).c_str(), r.seconds * 1000);
    if(const auto* rdma = std::get_if<RdmaTransfer>(&q.payload)) {
        out += strf(", x-amz-rdma-reply=%s", r.header("x-amz-rdma-reply").c_str());
        if(const std::string n = r.header("x-amz-rdma-bytes-transferred"); !n.empty())
            out += ", x-amz-rdma-bytes-transferred=" + n;
        TokenInfo t;
        if(decodeToken(rdma->token, t))
            out += strf("\n    token: address 0x%llx, length %llu, rkey 0x%x, LID %u, DCT 0x%x, GID %s; "
                        "server verb (inferred): RDMA %s", (unsigned long long)t.addr, (unsigned long long)t.size,
                t.rkey, t.lid, t.dctn, t.gid.c_str(), q.method == "PUT" ? "READ" : "WRITE");
        else
            out += "\n    token (not in the documented format): " + rdma->token;
    }
    if(cfg_.verbose > 1)
        out += "\n" + r.requestHead + r.responseHead + r.body;
    puts(out.c_str());
}

// ---- running ------------------------------------------------------------------------------------

namespace {

struct ConnectionSource : Source {
    std::string bucket;
    std::vector<char> started;
    bool usesBuffers() const override { return false; }
    bool next(Task& t, char*) override
    {
        if(started[t.slot])
            return false;
        started[t.slot] = 1;
        t.req.method = "HEAD";
        t.req.bucket = bucket;
        t.attempts = 2;
        return true;
    }
    bool tolerate(const Task&, const S3Response& r, const std::string&) override { return r.status == 403; }
};

void printProgress(const Progress& p, size_t files, uint64_t bytes, double current, double average, bool tty, bool last)
{
    std::string line = strf("%s %3.0f%%  %s / %s  %.2f GB/s now, %.2f GB/s average", p.verb.c_str(),
        p.totalBytes ? 100.0 * double(bytes) / double(p.totalBytes) : 100.0, humanBytes(bytes).c_str(),
        humanBytes(p.totalBytes).c_str(), current / 1e9, average / 1e9);
    line += strf(", %zu/%zu files", files, p.totalFiles);
    printf(tty ? "\r\033[K%s%s" : "%s%s", line.c_str(), tty && !last ? "" : "\n");
    fflush(stdout);
}

// The line that shows how far a transfer is, for somebody who watches. In a file it is one line every 5 seconds.
class ProgressLine {
public:
    ProgressLine(const Progress* progress, const Source& source, double start) :
        progress(progress), source(source), start(start), shown(start) {}

    void update(uint64_t bytes)
    {
        const double t = now();
        if(!progress || t - shown < (tty ? 0.25 : 5))
            return;
        printProgress(*progress, source.filesDone(), bytes, double(bytes - shownBytes) / (t - shown),
            double(bytes) / (t - start), tty, false);
        shown = t;
        shownBytes = bytes;
    }

    void finish(uint64_t bytes, double seconds) const
    {
        const double average = double(bytes) / seconds;
        if(progress && tty)
            printProgress(*progress, source.filesDone(), bytes, average, average, tty, true);
    }

private:
    const Progress* const progress; // null: show nothing
    const Source& source;
    const double start;
    const bool tty = isatty(STDOUT_FILENO);
    double shown; // when, and how many bytes it was then
    uint64_t shownBytes = 0;
};

} // namespace

void printRetries(const RetryStats& stats)
{
    if(!stats.retries)
        return;
    printf("%llu request%s had to be retried", (unsigned long long)stats.requests, stats.requests == 1 ? "" : "s");
    if(stats.retries > stats.requests)
        printf(", %llu times in all", (unsigned long long)stats.retries);
    printf(":\n");
    for(const std::string& reason : stats.reasons)
        printf("  %s\n", reason.c_str());
    if(stats.retries > stats.reasons.size())
        printf("  ...\n");
}

std::string slotTimeText(const RunStats& stats)
{
    if(stats.slots == 0 || stats.seconds <= 0)
        return "";
    const SlotSeconds& s = stats.slotSeconds;
    const double busy = s.queue + s.files + s.control + s.data + s.backoff;
    const double all = double(stats.slots) * stats.seconds;
    const std::pair<double, const char*> parts[] = {
        {s.data, "moved data"},
        {s.files, "read or wrote files"},
        {s.queue, "waited for an I/O thread"},
        {s.control, "made control requests"},
        {s.backoff, "waited before another attempt"},
        {std::max(0.0, all - busy), "had nothing to do"},
    };
    std::string text = strf("Of the %zu request slots, on average over %.2f s:\n", stats.slots, stats.seconds);
    for(const auto& [seconds, what] : parts)
        text += strf("  %8.2f  %s\n", seconds / stats.seconds, what);
    return text;
}

void Engine::openConnections(const std::string& bucket)
{
    ConnectionSource src;
    src.bucket = bucket;
    src.started.resize(slots());
    run(src);
}

RunStats Engine::run(Source& source, const Progress* progress)
{
    return execute(source, progress, &interrupted, std::numeric_limits<double>::infinity());
}

void Engine::cleanUp(Source& source, double seconds)
{
    execute(source, nullptr, nullptr, now() + seconds);
}

RunStats Engine::execute(Source& source, const Progress* progress, const CancelFlag* interrupt, double deadline)
{
    if(interrupt && *interrupt)
        throw Interrupted();
    source_ = &source;
    stop_ = false;
    failure_ = nullptr;
    retries_ = {};
    for(auto& w : workers_) {
        w->bytes = 0;
        w->dataSeconds = w->backoffSeconds = 0;
        w->ioSeconds = {};
    }
    RunStats stats;
    std::atomic<size_t> finished{0};
    const double start = now();
    std::vector<std::jthread> threads = startThreads([this, &finished](Worker& w) {
        work(w);
        finished++;
    });
    try {
        ProgressLine line(progress, source, start);
        for(; finished < threads.size(); usleep(2000)) {
            if(interrupt && *interrupt && !stop_)
                fail(std::make_exception_ptr(Interrupted()));
            if(now() > deadline && !stop_)
                fail(std::make_exception_ptr(Error("there was not enough time")));
            line.update(bytesDone());
        }
        stats.seconds = now() - start;
        line.finish(bytesDone(), stats.seconds);
    }
    catch(...) {
        fail(std::current_exception());
    }
    threads.clear(); // waits for them
    source_ = nullptr;

    stats.bytes = bytesDone();
    stats.slots = slots();
    stats.slotSeconds = slotSeconds();
    stats.retries = std::move(retries_);
    try {
        throwFailure();
    }
    catch(const Interrupted&) {
        if(!source.complete()) // otherwise it came too late to stop anything
            throw;
    }
    return stats;
}

SlotSeconds Engine::slotSeconds()
{
    SlotSeconds sum;
    for(auto& w : workers_) {
        const std::lock_guard lock(w->mutex);
        sum.queue += w->ioSeconds.queue;
        sum.files += w->ioSeconds.files;
        sum.control += w->ioSeconds.control;
        sum.data += w->dataSeconds;
        sum.backoff += w->backoffSeconds;
    }
    return sum;
}

uint64_t Engine::bytesDone() const
{
    uint64_t sum = 0;
    for(const auto& w : workers_)
        sum += w->bytes;
    return sum;
}
