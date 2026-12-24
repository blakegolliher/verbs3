// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "engine.h"

#include <algorithm>
#include <cstring>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

#include "arrival.h"
#include "ops.h"
#include "util.h"

static constexpr size_t HUGE_PAGE = 2 * 1024 * 1024;

volatile sig_atomic_t interrupted = 0;

void installSignalHandlers()
{
    struct sigaction sa{};
    sa.sa_handler = [](int) {
        static volatile sig_atomic_t before = 0; // not `interrupted`: bench clears that to clean up
        if(before) // the user really wants out
            _exit(130);
        before = 1;
        interrupted = 1;
    };
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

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

static void checkMemory(uint64_t need, bool pinned)
{
    const std::string hint = "\nUse fewer --threads, less --concurrency or a smaller --part-size.";
    if(need > availableMemory() / 10 * 9)
        throw Error("the buffers need " + humanBytes(need) + " (threads x concurrency x part size), but only " +
            humanBytes(availableMemory()) + " of memory is available." + hint);
    if(pinned && need > lockableMemory())
        throw Error("RDMA needs " + humanBytes(need) + " of locked memory (threads x concurrency x part size), but "
            "`ulimit -l` allows " + humanBytes(lockableMemory()) + "." + hint);
}

Engine::Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma) :
    s3_(s3), cfg_(cfg), rdma_(rdma), active_(rdma), bufSize_(roundUp(cfg.partSize, HUGE_PAGE))
{
    checkMemory(bufferBytes(), rdma);
    for(int t = 0; t < cfg.threads; t++) {
        auto w = std::make_unique<Worker>();
        w->multi = curl_multi_init();
        for(int c = 0; c < cfg.concurrency; c++) {
            auto s = std::make_unique<Slot>();
            s->index = size_t(t) * cfg.concurrency + c;
            s->conn = std::make_unique<S3Conn>(s3_, s->index);
            w->slots.push_back(std::move(s));
        }
        workers_.push_back(std::move(w));
    }
    // Faulting the pages in is most of the cost of registering them, so do that in parallel.
    std::vector<std::thread> threads;
    for(auto& w : workers_)
        threads.emplace_back([this, &w] {
            try {
                for(auto& s : w->slots)
                    newBuffer(*s);
            }
            catch(const std::exception& e) {
                fail(e.what());
            }
        });
    for(auto& t : threads)
        t.join();
    if(!error_.empty())
        throw Error(error_);
    // Measured on one NVMe drive: 8 to 32 threads read at full speed, 64 at little more than half of it.
    const size_t n = std::clamp<size_t>(slots(), 4, 16);
    for(size_t i = 0; i < n; i++)
        ioThreads_.emplace_back([this, i] { ioThread(i); });
}

Engine::~Engine()
{
    {
        const std::lock_guard lock(ioMutex_);
        ioStop_ = true;
    }
    ioCond_.notify_all();
    for(auto& t : ioThreads_)
        t.join();
    for(auto& w : workers_) {
        for(auto& s : w->slots) {
            s->reg.reset();
            if(s->buf)
                munmap(s->buf, bufSize_);
            s->conn.reset(); // before the multi handle that holds its connection
        }
        curl_multi_cleanup(w->multi);
    }
}

void Engine::newBuffer(Slot& s)
{
    void* p = mmap(nullptr, bufSize_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
    if(p == MAP_FAILED) {
        // No reserved huge pages. Ask for transparent ones, which need an aligned address.
        hugePages_ = false;
        char* raw = (char*)mmap(nullptr, bufSize_ + HUGE_PAGE, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if(raw == MAP_FAILED)
            throw Error("cannot allocate a " + humanBytes(bufSize_) + " buffer");
        char* aligned = (char*)roundUp(uint64_t(raw), HUGE_PAGE);
        if(aligned > raw)
            munmap(raw, aligned - raw);
        if(const size_t tail = raw + HUGE_PAGE - aligned)
            munmap(aligned + bufSize_, tail);
        madvise(aligned, bufSize_, MADV_HUGEPAGE);
        p = aligned;
    }
    memset(p, 0, bufSize_);
    s.buf = (char*)p;
    if(rdma_)
        s.reg = rdma_->registerBuffer(p, std::min<uint64_t>(bufSize_, MAX_TOKEN_BYTES));
}

void Engine::fillBuffers()
{
    std::vector<std::thread> threads;
    for(auto& w : workers_)
        threads.emplace_back([this, &w] {
            for(auto& s : w->slots)
                fillRandom(s->buf, bufSize_);
        });
    for(auto& t : threads)
        t.join();
}

// After a failed RDMA request the server may still read or write the buffer. Deregistering revokes
// that, but the next registration can get the same memory key. So move on to a new address and keep
// the old one mapped without access rights: a late RDMA operation then fails instead of hitting data
// that belongs to another request.
void Engine::replaceBuffer(Slot& s, bool keepData)
{
    char* old = s.buf;
    std::unique_ptr<RdmaBuffer> oldReg = std::move(s.reg);
    newBuffer(s); // while the old one is still registered, so that it can't get the same key
    oldReg.reset();
    if(keepData)
        memcpy(s.buf, old, bufSize_);
    mmap(old, bufSize_, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
}

void Engine::fail(const std::string& message)
{
    const std::lock_guard lock(errorMutex_);
    if(error_.empty())
        error_ = message;
    stop_ = true;
}

// ---- I/O threads --------------------------------------------------------------------------------

void Engine::ioThread(size_t index)
{
    S3Conn control(s3_, index);
    control.cancelOn(&stop_);
    for(;;) {
        std::function<void(S3Conn&)> job;
        {
            std::unique_lock lock(ioMutex_);
            ioCond_.wait(lock, [this] { return ioStop_ || !ioQueue_.empty(); });
            if(ioQueue_.empty())
                return;
            job = std::move(ioQueue_.front());
            ioQueue_.pop_front();
        }
        job(control);
    }
}

void Engine::submit(Worker& w, Slot& s, bool fill)
{
    s.state = fill ? Slot::Fill : Slot::Drain;
    w.ioPending++;
    inDisk_++;
    {
        const std::lock_guard lock(ioMutex_);
        ioQueue_.push_back([this, &w, &s, fill](S3Conn& control) {
            try {
                if(!stop_)
                    fill ? source_->fill(s.task, s.buf, control) : source_->drain(s.task, s.buf, control);
            }
            catch(const std::exception& e) {
                fail(e.what());
            }
            inDisk_--;
            {
                const std::lock_guard lock(w.mutex);
                w.ioDone.push_back(&s);
            }
            curl_multi_wakeup(w.multi);
            w.ioPending--; // last: the worker may leave as soon as this is zero
        });
    }
    ioCond_.notify_one();
}

// ---- worker threads -----------------------------------------------------------------------------

void Engine::begin(Worker& w, Slot& s)
{
    s.task = {};
    s.attempt = 0;
    if(stop_ || !source_->next(s.index, s.task, s.buf)) {
        s.state = Slot::Done;
        w.busy--;
    }
    else if(source_->needsFill(s.task))
        submit(w, s, true);
    else
        startRequest(w, s);
}

void Engine::startRequest(Worker& w, Slot& s)
{
    S3Request& r = s.task.req;
    const bool put = r.method == "PUT";
    r.rdmaToken = nullptr;
    r.payloadLen = s.task.len;
    if(s.task.len && active_) {
        if(!put)
            s.stamp = stampBuffer(s.buf, s.task.len);
        s.token = s.reg->token(0, s.task.len, s.conn->path().nic);
        r.rdmaToken = s.token.c_str();
    }
    else if(s.task.len && put)
        r.body = s.buf, r.bodyLen = s.task.len;
    else if(s.task.len)
        r.sink = s.buf, r.sinkLen = s.task.len;
    s.state = Slot::Net;
    inNet_++;
    s.t0 = now();
    curl_multi_add_handle(w.multi, s.conn->start(r));
}

void Engine::requestDone(Worker& w, Slot& s, CURLcode code)
{
    curl_multi_remove_handle(w.multi, s.conn->handle());
    const S3Response r = s.conn->finish(code);
    const double seconds = now() - s.t0;
    const std::string token = std::exchange(s.token, {});
    inNet_--;
    s.state = Slot::Done; // until the code below decides what is next

    const S3Request& q = s.task.req;
    const bool rdma = !token.empty(), put = q.method == "PUT";
    std::string problem;
    if(rdma) {
        problem = rdmaProblem(r, put, s.task.len);
        const size_t missing = problem.empty() && !put ? missingBlocks(s.buf, s.task.len, s.stamp) : 0;
        if(missing)
            problem = s.task.len < 8 ? "these few bytes can't be told apart from missing data" : // by chance
                strf("the server reported success, but %zu KiB or more never arrived", missing * STAMP_DISTANCE / 1024);
    }
    else if(!r.ok())
        problem = r.error();
    else if(q.sink && r.sinkBytes != s.task.len)
        problem = strf("got %zu bytes instead of %zu", r.sinkBytes, s.task.len);
    if(cfg_.verbose && s.task.len)
        logRequest(s, r, token);

    if(problem.empty()) {
        if(s.task.len && s.t0 >= source_->start())
            w.latencies.push_back(float(seconds));
        if(source_->finish(s.task, r, s.buf))
            submit(w, s, false);
        else
            taskDone(w, s);
        return;
    }
    if(rdma)
        replaceBuffer(s, put);
    const std::string what = q.method + " s3://" + q.bucket + "/" + q.key +
        (s.task.len ? strf(" (offset %llu, %zu bytes)", (unsigned long long)s.task.offset, s.task.len) : "") + ": " + problem;
    if(++s.attempt >= s.task.attempts || !retryable(r, rdma))
        return fail(what);
    retries_++;
    {
        const std::lock_guard lock(errorMutex_);
        if(retryReasons_.size() < 20)
            retryReasons_.push_back(what);
    }
    if(cfg_.verbose)
        fprintf(stderr, "retrying %s\n", what.c_str());
    s.state = Slot::Backoff;
    s.retryAt = now() + 0.1 * (1 << (2 * (s.attempt - 1)));
}

void Engine::taskDone(Worker& w, Slot& s)
{
    bytes_ += s.task.len;
    begin(w, s);
}

void Engine::work(Worker& w)
{
    try {
        w.busy = w.slots.size();
        for(auto& s : w.slots)
            begin(w, *s);
        std::vector<Slot*> ready;
        while(w.busy && !stop_) {
            {
                const std::lock_guard lock(w.mutex);
                ready.swap(w.ioDone);
            }
            for(Slot* s : ready)
                if(!stop_)
                    s->state == Slot::Fill ? startRequest(w, *s) : taskDone(w, *s);
            ready.clear();
            for(auto& s : w.slots)
                if(s->state == Slot::Backoff && now() >= s->retryAt)
                    startRequest(w, *s);

            int running = 0, left = 0;
            curl_multi_perform(w.multi, &running);
            bool progress = false;
            while(CURLMsg* m = curl_multi_info_read(w.multi, &left)) {
                if(m->msg != CURLMSG_DONE)
                    continue;
                const CURLcode code = m->data.result; // removing the handle invalidates m
                for(auto& s : w.slots)
                    if(s->conn->handle() == m->easy_handle) {
                        requestDone(w, *s, code);
                        break;
                    }
                progress = true;
            }
            if(!progress && w.busy)
                curl_multi_poll(w.multi, nullptr, 0, 50, nullptr);
        }
    }
    catch(const std::exception& e) {
        fail(e.what());
    }
    // Normally nothing is left here. After an error or Ctrl-C, drop what is still in flight.
    for(auto& s : w.slots)
        if(s->state == Slot::Net) {
            curl_multi_remove_handle(w.multi, s->conn->handle());
            s->token = {};
            inNet_--;
            if(rdma_)
                replaceBuffer(*s, false);
        }
    while(w.ioPending)
        usleep(1000);
    w.ioDone.clear();
    for(auto& s : w.slots)
        s->state = Slot::Done;
}

void Engine::logRequest(const Slot& s, const S3Response& r, const std::string& token)
{
    const S3Request& q = s.task.req;
    std::string out = strf("%s %s part %u: HTTP %ld from %s, %s in %.2f ms", q.method.c_str(), q.key.c_str(),
        s.task.part + 1, r.status, r.serverIp.c_str(), humanBytes(s.task.len).c_str(), r.seconds * 1000);
    if(!token.empty()) {
        out += strf(", x-amz-rdma-reply=%s", r.header("x-amz-rdma-reply").c_str());
        if(const std::string n = r.header("x-amz-rdma-bytes-transferred"); !n.empty())
            out += ", x-amz-rdma-bytes-transferred=" + n;
        TokenInfo t;
        if(decodeToken(token, t))
            out += strf("\n    token: address 0x%llx, length %llu, rkey 0x%x, LID %u, DCT 0x%x, GID %s; "
                        "server verb (inferred): RDMA %s", (unsigned long long)t.addr, (unsigned long long)t.size,
                t.rkey, t.lid, t.dctn, t.gid.c_str(), q.method == "PUT" ? "READ" : "WRITE");
        else
            out += "\n    token (not in the documented format): " + token;
    }
    if(cfg_.verbose > 1)
        out += "\n" + r.requestHead + r.responseHead + r.body;
    puts(out.c_str());
}

// ---- running ------------------------------------------------------------------------------------

namespace {

struct ConnectSource : Source {
    std::string bucket;
    std::vector<char> started;
    bool next(size_t slot, Task& t, char*) override
    {
        if(started[slot])
            return false;
        started[slot] = 1;
        t.req.method = "HEAD";
        t.req.bucket = bucket;
        t.attempts = 2;
        return true;
    }
};

void printProgress(const Progress& p, uint64_t bytes, double current, double average, bool tty, bool last)
{
    std::string line = strf("%s %3.0f%%  %s / %s  %.2f GB/s now, %.2f GB/s average", p.verb.c_str(),
        p.totalBytes ? 100.0 * double(bytes) / double(p.totalBytes) : 100.0, humanBytes(bytes).c_str(),
        humanBytes(p.totalBytes).c_str(), current / 1e9, average / 1e9);
    if(p.filesDone)
        line += strf(", %zu/%zu files", p.filesDone->load(), p.totalFiles);
    printf(tty ? "\r\033[K%s%s" : "%s%s", line.c_str(), tty && !last ? "" : "\n");
    fflush(stdout);
}

} // namespace

void printRetries(const RunStats& st)
{
    if(!st.retries)
        return;
    printf("%llu request%s had to be retried:\n", (unsigned long long)st.retries, st.retries == 1 ? "" : "s");
    for(const std::string& r : st.retryReasons)
        printf("  %s\n", r.c_str());
    if(st.retries > st.retryReasons.size())
        printf("  ...\n");
}

void Engine::connect(const std::string& bucket)
{
    ConnectSource src;
    src.bucket = bucket;
    src.started.resize(slots());
    run(src);
}

RunStats Engine::run(Source& source, const Progress* progress)
{
    source_ = &source;
    stop_ = false;
    error_.clear();
    retryReasons_.clear();
    bytes_ = retries_ = 0;
    std::atomic<size_t> running{workers_.size()};
    std::vector<std::thread> threads;
    const double t0 = now();
    for(auto& w : workers_) {
        w->latencies.clear();
        threads.emplace_back([this, &w, &running] {
            work(*w);
            running--;
        });
    }

    const bool tty = isatty(STDOUT_FILENO);
    const double interval = tty ? 0.25 : 5;
    RunStats st;
    double shown = t0;
    uint64_t shownBytes = 0, samples = 0;
    while(running) {
        usleep(2000);
        if(interrupted)
            fail("interrupted");
        st.waitingForDisk += inDisk_;
        st.waitingForNetwork += inNet_;
        samples++;
        const double t = now();
        if(progress && t - shown >= interval) {
            const uint64_t b = bytes_;
            printProgress(*progress, b, double(b - shownBytes) / (t - shown), double(b) / (t - t0), tty, false);
            shown = t;
            shownBytes = b;
        }
    }
    st.seconds = now() - t0;
    for(auto& t : threads)
        t.join();
    st.bytes = bytes_;
    st.retries = retries_;
    st.retryReasons = retryReasons_;
    st.waitingForDisk /= double(samples ? samples : 1);
    st.waitingForNetwork /= double(samples ? samples : 1);
    for(auto& w : workers_)
        st.latencies.insert(st.latencies.end(), w->latencies.begin(), w->latencies.end());
    if(progress && tty) {
        const double avg = double(st.bytes) / st.seconds;
        printProgress(*progress, st.bytes, avg, avg, tty, true);
    }
    if(!error_.empty() && !source.complete()) // Ctrl-C may come when everything is already done
        throw Error(error_);
    return st;
}
