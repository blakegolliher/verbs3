// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "engine.h"

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#include "arrival.h"
#include "ops.h"
#include "protocol.h"
#include "thread.h"
#include "util.h"

namespace verbs3 {

// Empty if every sample of the buffer changed since it was stamped
static std::string MissingDataProblem(const char* buf, size_t size,
                                      uint64_t stamp) {
  const size_t unchanged = UnchangedStamps(buf, size, stamp);
  if (unchanged == 0) {
    return "";
  }
  if (size < 8) {  // then the data can be equal to the stamp by chance
    return "these few bytes can't be told apart from missing data";
  }
  return StrFormat(
      "the server reported success, but data is missing: %zu samples in the "
      "buffer didn't change",
      unchanged);
}

// "PUT s3://bucket/key (offset 0, 1024 bytes)"
static std::string NameOf(const Task& t) {
  const std::string range =
      t.len ? StrFormat(" (offset %llu, %zu bytes)",
                        static_cast<unsigned long long>(t.offset), t.len)
            : "";
  return t.req.method + " s3://" + t.req.bucket + "/" + t.req.key + range;
}

static void CheckMulti(CURLMcode code, const char* what) {
  if (code != CURLM_OK) {
    throw Error(std::string("libcurl can't ") + what + ": " +
                curl_multi_strerror(code));
  }
}

// ---- setting up -------------------------------------------------------------

Engine::Engine(const S3Config& s3, const EngineConfig& cfg, Rdma* rdma)
    : s3_(s3),
      cfg_(cfg),
      rdma_(rdma),
      transport_(rdma ? Transport::kRdma : Transport::kTcp),
      buf_size_(cfg.buffers.BufferSize()) {
  const BufferPlan& plan = cfg.buffers;
  size_t index = 0;
  for (int t = 0; t < plan.threads; t++) {
    auto w = std::make_unique<Worker>();
    w->multi.reset(curl_multi_init());
    if (!w->multi) {
      throw Error("can't initialize libcurl");
    }
    for (int c = 0; c < plan.concurrency; c++) {
      w->slots.push_back(std::make_unique<Slot>());
      w->slots.back()->index = index++;
    }
    w->slots_in[static_cast<size_t>(SlotState::kIdle)] = w->slots.size();
    w->returned.reserve(w->slots.size());
    workers_.push_back(std::move(w));
  }
  // Faulting the pages in is most of the cost of registering them, so do that
  // in parallel.
  StartThreads([this](Worker& w) {
    for (const auto& s : w.slots) {
      if (!stop_) {
        ThrowIfInterrupted();
        Prepare(w, *s, true);
      }
    }
  }).clear();
  ThrowFailure();
  // Measured on one NVMe drive: 8 to 32 threads read at full speed, 64 at
  // little more than half of it.
  pool_ =
      std::make_unique<IoPool>(s3_, std::clamp<size_t>(slots(), 4, 16), stop_);
}

std::vector<std::jthread> Engine::StartThreads(
    const std::function<void(Worker&)>& function) {
  std::vector<std::jthread> threads;
  try {
    threads.reserve(workers_.size());
    for (auto& w : workers_) {
      threads.push_back(StartThread([this, &worker = *w, function] {
        try {
          function(worker);
        } catch (...) {
          Fail(std::current_exception());
        }
      }));
    }
  } catch (...) {
    Fail(std::current_exception());
  }
  return threads;
}

// Makes what the slot is missing: everything at first, and later what was given
// up after a failure.
void Engine::Prepare(Worker& w, Slot& s, bool buffer) {
  if (!s.conn) {
    s.conn = std::make_unique<S3Conn>(s3_, s.index);
    w.slot_of[s.conn->handle()] = &s;
  }
  if (buffer && !s.buffer) {
    s.buffer = std::make_unique<TransferBuffer>(buf_size_, rdma_);
  }
}

void Engine::SetTransport(Transport transport) {
  if (transport == Transport::kRdma && !rdma_) {
    throw Error("the engine has no RDMA: its buffers are not registered");
  }
  transport_ = transport;
}

void Engine::FillBuffers() {
  StartThreads([this](Worker& w) {
    for (auto& s : w.slots) {
      if (s->buffer) {
        FillRandom(s->data(), buf_size_);
      }
    }
  }).clear();
  ThrowFailure();
}

bool Engine::HasHugePages() const {
  return std::all_of(workers_.begin(), workers_.end(), [](const auto& w) {
    return std::all_of(w->slots.begin(), w->slots.end(), [](const auto& s) {
      return s->buffer && s->buffer->HasHugePages();
    });
  });
}

// ---- failures ---------------------------------------------------------------

void Engine::Fail(std::exception_ptr reason) noexcept {
  const std::lock_guard lock(mutex_);
  if (!failure_) {
    failure_ = std::move(reason);
  }
  stop_ = true;
}

void Engine::ThrowFailure() {
  std::exception_ptr failure;
  {
    const std::lock_guard lock(mutex_);
    failure = std::exchange(failure_, nullptr);
  }
  if (!failure) {
    return;
  }
  try {
    std::rethrow_exception(failure);
  } catch (const Error&) {
    throw;
  } catch (const std::bad_alloc&) {
    throw Error("not enough memory");
  } catch (const std::exception& e) {
    throw Error(e.what());
  } catch (...) {
    throw Error("unknown error");
  }
}

// ---- I/O threads ------------------------------------------------------------

// Hands the slot to an I/O thread, until HandleReturnedSlots() or ShutDown()
// takes it back.
void Engine::Submit(Worker& w, Slot& s, IoOperation operation) {
  pool_->Submit([this, &w, &s, operation, queued = Now()](S3Conn& control) {
    const double start = Now();
    const double control_before = control.busy_seconds();
    RunIo(w, s, operation, control);
    const double end = Now();
    const double control_seconds = control.busy_seconds() - control_before;
    {
      const std::lock_guard lock(w.mutex);
      w.io_seconds.queue += start - queued;
      w.io_seconds.files += end - start - control_seconds;
      w.io_seconds.control += control_seconds;
      w.returned.push_back(&s);
      w.slot_returned.notify_one();
    }
    // If this fails, the worker notices the slot a little later. The handle
    // still exists, even if the run is over by now, because the threads of the
    // pool end before the workers are destroyed.
    (void)curl_multi_wakeup(w.multi.get());
  });
  Enter(w, s,
        operation == IoOperation::kFill ? SlotState::kFilling
                                        : SlotState::kDraining);
}

void Engine::RunIo(Worker& w, Slot& s, IoOperation operation,
                   S3Conn& control) noexcept {
  try {
    if (stop_) {
      return;
    }
    if (operation == IoOperation::kFill) {
      source_->Fill(s.task, s.data(), control);
    } else {
      source_->Drain(s.task, s.data(), control);
      w.bytes += s.task.len;
    }
  } catch (...) {
    Fail(std::current_exception());
  }
}

// ---- worker threads ---------------------------------------------------------

void Engine::Work(Worker& w) noexcept {
  try {
    for (auto& s : w.slots) {
      Begin(w, *s);
    }
    while (w.SlotsWithTask() > 0 && !stop_) {
      HandleReturnedSlots(w);
      StartDueRetries(w);
      if (!HandleFinishedRequests(w)) {
        Wait(w);
      }
    }
  } catch (...) {
    Fail(std::current_exception());
  }
  ShutDown(w);
}

void Engine::HandleReturnedSlots(Worker& w) {
  // At most one per slot, because the network has to go on too
  for (size_t i = 0; i < w.slots.size(); i++) {
    Slot* s = nullptr;
    {
      const std::lock_guard lock(w.mutex);
      if (w.returned.empty()) {
        return;
      }
      s = w.returned.front();
      w.returned.erase(w.returned.begin());
    }
    const bool filled = s->state == SlotState::kFilling;
    Enter(w, *s, SlotState::kIdle);
    if (stop_) {  // then the buffer may be only half full
      return;
    }
    if (filled) {
      StartRequest(w, *s);
    } else {
      Begin(w, *s);
    }
  }
}

void Engine::StartDueRetries(Worker& w) {
  if (w.count(SlotState::kBackoff) == 0) {
    return;
  }
  for (auto& s : w.slots) {
    if (const double time = Now();
        s->state == SlotState::kBackoff && time >= s->retry_at) {
      w.backoff_seconds += time - s->backoff_since;
      StartRequest(w, *s);
    }
  }
}

bool Engine::HandleFinishedRequests(Worker& w) {
  int running = 0;
  CheckMulti(curl_multi_perform(w.multi.get(), &running), "transfer data");
  bool any = false;
  CURLcode result = CURLE_OK;
  while (Slot* s = NextFinished(w, result)) {
    RequestDone(w, *s, result);
    any = true;
  }
  return any;
}

Engine::Slot* Engine::NextFinished(Worker& w, CURLcode& result) {
  int left = 0;
  while (const CURLMsg* message = curl_multi_info_read(w.multi.get(), &left)) {
    if (message->msg == CURLMSG_DONE) {
      result = message->data.result;
      return w.slot_of.at(message->easy_handle);
    }
  }
  return nullptr;
}

void Engine::Wait(Worker& w) {
  // to look at stop_, and in case that a wakeup got lost
  double seconds = 0.05;
  if (w.count(SlotState::kBackoff) > 0) {
    for (auto& s : w.slots) {
      if (s->state == SlotState::kBackoff) {
        seconds = std::clamp(s->retry_at - Now(), 0.0, seconds);
      }
    }
  }
  CheckMulti(curl_multi_poll(w.multi.get(), nullptr, 0,
                             static_cast<int>(seconds * 1000), nullptr),
             "wait for data");
}

// The end of every run. Normally all slots are idle by now. After a failure or
// Ctrl-C, this takes them all back: afterwards nothing uses the source any
// more, and no server can reach a buffer that is used again.
void Engine::ShutDown(Worker& w) noexcept {
  const auto attempt = [this](const auto& step) {
    try {
      step();
    } catch (...) {
      Fail(std::current_exception());
    }
  };
  // Answers that nobody has looked at yet
  CURLcode result = CURLE_OK;
  while (Slot* s = NextFinished(w, result)) {
    attempt([&] {
      S3Response unused;
      TakeAnswer(w, *s, result, unused);
    });
  }
  for (auto& s : w.slots) {
    if (s->state != SlotState::kSending) {
      continue;
    }
    if (s->conn->sent()) {
      s->task.unclear = true;
      attempt([&] { source_->AttemptEnded(s->task, S3Response()); });
    }
    if (curl_multi_remove_handle(w.multi.get(), s->conn->handle()) !=
        CURLM_OK) {
      w.slot_of.erase(s->conn->handle());
      s->conn.reset();  // libcurl removes it here, whatever its state is
    }
  }
  {
    std::unique_lock lock(w.mutex);
    w.slot_returned.wait(lock,
                         [&w] { return w.returned.size() == w.SlotsInIo(); });
    w.returned.clear();
  }
  for (auto& s : w.slots) {
    Enter(w, *s, SlotState::kIdle);
    if (s->exposed) {
      attempt([&] { RetireBuffer(*s); });
    }
    if (s->task.unclear) {
      attempt([&] { source_->Abandoned(s->task); });
    }
    s->task = {};  // the next run has nothing to do with it
  }
}

// ---- the way of a task ------------------------------------------------------

void Engine::Enter(Worker& w, Slot& s, SlotState state) {
  w.slots_in[static_cast<size_t>(s.state)]--;
  w.slots_in[static_cast<size_t>(state)]++;
  s.state = state;
}

// Gives an idle slot its next task. Without one, it stays idle.
void Engine::Begin(Worker& w, Slot& s) {
  s.task = {};
  s.failures = 0;
  if (stop_) {
    return;
  }
  Prepare(w, s, source_->UsesBuffers());
  s.task.slot = s.index;
  if (!source_->Next(s.task, s.data())) {
    return;
  }
  CheckTask(s);
  if (source_->NeedsFill(s.task)) {
    Submit(w, s, IoOperation::kFill);
  } else {
    StartRequest(w, s);
  }
}

// A source that asks for the impossible would overwrite other memory
void Engine::CheckTask(const Slot& s) const {
  const size_t space =
      s.buffer && s.task.transfer != Transfer::kNone ? buf_size_ : 0;
  if (s.task.len > space) {
    throw Error(
        StrFormat("%s of %zu bytes doesn't fit into the buffer of %zu bytes",
                  s.task.req.method.c_str(), s.task.len, space));
  }
}

Payload Engine::PayloadFor(const Slot& s) const {
  const Task& t = s.task;
  if (t.transfer == Transfer::kNone) {
    return NoPayload{};
  }
  // there is nothing to move in an empty object
  if (transport_ == Transport::kRdma && t.len > 0) {
    return RdmaTransfer{s.buffer->Token(t.len, s.conn->path().nic), t.len};
  }
  if (t.transfer == Transfer::kUpload) {
    return HttpUpload{s.data(), t.len};
  }
  return HttpDownload{s.data(), t.len};
}

void Engine::StartRequest(Worker& w, Slot& s) {
  s.task.req.payload = PayloadFor(s);
  const bool rdma = std::holds_alternative<RdmaTransfer>(s.task.req.payload);
  if (rdma && s.task.transfer == Transfer::kDownload) {
    s.stamp = StampBuffer(s.data(), s.task.len);
  }

  CURL* const easy = s.conn->Start(s.task.req);
  CheckMulti(curl_multi_add_handle(w.multi.get(), easy), "start a request");
  s.exposed = rdma;
  Enter(w, s, SlotState::kSending);
}

std::string Engine::TakeAnswer(Worker& w, Slot& s, CURLcode result,
                               S3Response& r) {
  const bool was_unclear = std::exchange(s.task.unclear, true);
  CheckMulti(curl_multi_remove_handle(w.multi.get(), s.conn->handle()),
             "end a request");
  Enter(w, s, SlotState::kIdle);
  r = s.conn->Finish(result);
  w.data_seconds += r.seconds;
  source_->AttemptEnded(s.task, r);
  const bool rdma = std::holds_alternative<RdmaTransfer>(s.task.req.payload);

  std::string problem = PayloadProblem(s.task.req, r);
  if (problem.empty() && rdma && s.task.transfer == Transfer::kDownload) {
    problem = MissingDataProblem(s.data(), s.task.len, s.stamp);
  }
  if (cfg_.verbose && s.task.transfer != Transfer::kNone) {
    LogRequest(s, r);
  }
  if (!problem.empty()) {
    // after a success, only the data didn't arrive completely
    s.task.unclear =
        was_unclear || r.HttpSucceeded() || Classify(r) == Answer::kUnclear;
    return NameOf(s.task) + ": " + problem;
  }
  // the server says that it is done, and all of the data is there
  s.exposed = false;
  s.task.unclear = false;
  return "";
}

void Engine::RequestDone(Worker& w, Slot& s, CURLcode result) {
  S3Response r;
  if (const std::string problem = TakeAnswer(w, s, result, r);
      !problem.empty()) {
    return RequestFailed(w, s, r, problem);
  }
  switch (source_->Finish(s.task, r, s.data())) {
    case FinishAction::kDrain:
      return Submit(w, s, IoOperation::kDrain);
    case FinishAction::kComplete:
      w.bytes += s.task.len;
      return Begin(w, s);
  }
}

void Engine::RequestFailed(Worker& w, Slot& s, const S3Response& r,
                           const std::string& problem) {
  const bool rdma = std::holds_alternative<RdmaTransfer>(s.task.req.payload);
  s.failures++;
  if (s.failures < s.task.attempts && Retryable(r, rdma)) {
    return Retry(w, s, problem);
  }
  if (!source_->Tolerate(s.task, r, problem)) {
    throw Error(problem);
  }
  if (s.exposed) {
    RetireBuffer(s);
  }
  Begin(w, s);
}

void Engine::Retry(Worker& w, Slot& s, const std::string& problem) {
  if (s.exposed) {
    try {
      ReplaceBuffer(s);
    } catch (const Error& e) {
      throw Error(problem + ". It can't be repeated: " + e.what());
    }
  }
  {
    const std::lock_guard lock(mutex_);
    if (s.failures == 1) {
      retries_.requests++;
    }
    retries_.retries++;
    if (retries_.reasons.size() < 20) {
      retries_.reasons.push_back(problem);
    }
  }
  if (cfg_.verbose) {
    fprintf(stderr, "retrying %s\n", problem.c_str());
  }
  s.backoff_since = Now();
  s.retry_at = s.backoff_since + cfg_.retry_delay(s.failures);
  Enter(w, s, SlotState::kBackoff);
}

// The server may still use the buffer, see buffer.h. If the slot needs another
// one, Prepare() makes it.
void Engine::RetireBuffer(Slot& s) {
  s.exposed = false;
  TransferBuffer::Retire(std::move(s.buffer));
}

void Engine::ReplaceBuffer(Slot& s) {
  // While the old registration still exists, so that the new one can't get the
  // same key
  auto fresh = std::make_unique<TransferBuffer>(buf_size_, rdma_);
  if (s.task.transfer == Transfer::kUpload) {
    memcpy(fresh->data(), s.data(), s.task.len);
  }
  RetireBuffer(s);
  s.buffer = std::move(fresh);
}

void Engine::LogRequest(const Slot& s, const S3Response& r) {
  const S3Request& q = s.task.req;
  std::string out = StrFormat("%s %s part %u: HTTP %ld from %s, %s in %.2f ms",
                              q.method.c_str(), q.key.c_str(), s.task.part + 1,
                              r.status, r.server_ip.c_str(),
                              HumanBytes(s.task.len).c_str(), r.seconds * 1000);
  if (const auto* rdma = std::get_if<RdmaTransfer>(&q.payload)) {
    out += StrFormat(", x-amz-rdma-reply=%s",
                     r.Header("x-amz-rdma-reply").c_str());
    if (const std::string n = r.Header("x-amz-rdma-bytes-transferred");
        !n.empty()) {
      out += ", x-amz-rdma-bytes-transferred=" + n;
    }
    TokenInfo t;
    if (DecodeToken(rdma->token, t)) {
      out += StrFormat(
          "\n    token: address 0x%llx, length %llu, rkey 0x%x, LID %u, DCT "
          "0x%x, GID %s; server verb (inferred): RDMA %s",
          static_cast<unsigned long long>(t.addr),
          static_cast<unsigned long long>(t.size), t.rkey, t.lid, t.dctn,
          t.gid.c_str(), q.method == "PUT" ? "READ" : "WRITE");
    } else {
      out += "\n    token (not in the documented format): " + rdma->token;
    }
  }
  if (cfg_.verbose > 1) {
    out += "\n" + r.request_head + r.response_head + r.body;
  }
  puts(out.c_str());
}

// ---- running ----------------------------------------------------------------

namespace {

struct ConnectionSource : Source {
  std::string bucket;
  std::vector<char> started;
  bool UsesBuffers() const override { return false; }
  bool Next(Task& t, char*) override {
    if (started[t.slot]) {
      return false;
    }
    started[t.slot] = 1;
    t.req.method = "HEAD";
    t.req.bucket = bucket;
    t.attempts = 2;
    return true;
  }
  bool Tolerate(const Task&, const S3Response& r, const std::string&) override {
    return r.status == 403;
  }
};

void PrintProgress(const Progress& p, size_t files, uint64_t bytes,
                   double current, double average, bool tty, bool last) {
  std::string line = StrFormat(
      "%s %3.0f%%  %s / %s  %.2f GB/s now, %.2f GB/s average", p.verb.c_str(),
      p.total_bytes ? 100.0 * static_cast<double>(bytes) /
                          static_cast<double>(p.total_bytes)
                    : 100.0,
      HumanBytes(bytes).c_str(), HumanBytes(p.total_bytes).c_str(),
      current / 1e9, average / 1e9);
  line += StrFormat(", %zu/%zu files", files, p.total_files);
  printf(tty ? "\r\033[K%s%s" : "%s%s", line.c_str(), tty && !last ? "" : "\n");
  fflush(stdout);
}

// The line that shows how far a transfer is, for somebody who watches. In a
// file it is one line every 5 seconds.
class ProgressLine {
 public:
  ProgressLine(const Progress* progress, const Source& source, double start)
      : progress_(progress), source_(source), start_(start), shown_(start) {}

  void Update(uint64_t bytes) {
    const double t = Now();
    if (!progress_ || t - shown_ < (tty_ ? 0.25 : 5)) {
      return;
    }
    PrintProgress(*progress_, source_.files_done(), bytes,
                  static_cast<double>(bytes - shown_bytes_) / (t - shown_),
                  static_cast<double>(bytes) / (t - start_), tty_, false);
    shown_ = t;
    shown_bytes_ = bytes;
  }

  void Finish(uint64_t bytes, double seconds) const {
    const double average = static_cast<double>(bytes) / seconds;
    if (progress_ && tty_) {
      PrintProgress(*progress_, source_.files_done(), bytes, average, average,
                    tty_, true);
    }
  }

 private:
  const Progress* const progress_;  // null: show nothing
  const Source& source_;
  const double start_;
  const bool tty_ = isatty(STDOUT_FILENO);
  double shown_;  // when, and how many bytes it was then
  uint64_t shown_bytes_ = 0;
};

}  // namespace

void PrintRetries(const RetryStats& stats) {
  if (!stats.retries) {
    return;
  }
  printf("%llu request%s had to be retried",
         static_cast<unsigned long long>(stats.requests),
         stats.requests == 1 ? "" : "s");
  if (stats.retries > stats.requests) {
    printf(", %llu times in all",
           static_cast<unsigned long long>(stats.retries));
  }
  printf(":\n");
  for (const std::string& reason : stats.reasons) {
    printf("  %s\n", reason.c_str());
  }
  if (stats.retries > stats.reasons.size()) {
    printf("  ...\n");
  }
}

std::string SlotTimeText(const RunStats& stats) {
  if (stats.slots == 0 || stats.seconds <= 0) {
    return "";
  }
  const SlotSeconds& s = stats.slot_seconds;
  const double busy = s.queue + s.files + s.control + s.data + s.backoff;
  const double all = static_cast<double>(stats.slots) * stats.seconds;
  const std::pair<double, const char*> parts[] = {
      {s.data, "moved data"},
      {s.files, "read or wrote files"},
      {s.queue, "waited for an I/O thread"},
      {s.control, "made control requests"},
      {s.backoff, "waited before another attempt"},
      {std::max(0.0, all - busy), "had nothing to do"},
  };
  std::string text =
      StrFormat("Of the %zu request slots, on average over %.2f s:\n",
                stats.slots, stats.seconds);
  for (const auto& [seconds, what] : parts) {
    text += StrFormat("  %8.2f  %s\n", seconds / stats.seconds, what);
  }
  return text;
}

void Engine::OpenConnections(const std::string& bucket) {
  ConnectionSource src;
  src.bucket = bucket;
  src.started.resize(slots());
  Run(src);
}

RunStats Engine::Run(Source& source, const Progress* progress) {
  return Execute(source, progress, &interrupted,
                 std::numeric_limits<double>::infinity());
}

void Engine::CleanUp(Source& source, double seconds) {
  Execute(source, nullptr, nullptr, Now() + seconds);
}

void Engine::ResetRun() {
  stop_ = false;
  failure_ = nullptr;
  retries_ = {};
  for (auto& w : workers_) {
    w->bytes = 0;
    w->data_seconds = 0;
    w->backoff_seconds = 0;
    w->io_seconds = {};
  }
}

RunStats Engine::Execute(Source& source, const Progress* progress,
                         const CancelFlag* interrupt, double deadline) {
  if (interrupt && *interrupt) {
    throw Interrupted();
  }
  ResetRun();
  source_ = &source;
  RunStats stats;
  std::atomic<size_t> finished{0};
  const double start = Now();
  std::vector<std::jthread> threads =
      StartThreads([this, &finished](Worker& w) {
        Work(w);
        finished++;
      });
  try {
    ProgressLine line(progress, source, start);
    for (; finished < threads.size(); usleep(2000)) {
      if (interrupt && *interrupt && !stop_) {
        Fail(std::make_exception_ptr(Interrupted()));
      }
      if (Now() > deadline && !stop_) {
        Fail(std::make_exception_ptr(Error("there was not enough time")));
      }
      line.Update(BytesDone());
    }
    stats.seconds = Now() - start;
    line.Finish(BytesDone(), stats.seconds);
  } catch (...) {
    Fail(std::current_exception());
  }
  threads.clear();  // waits for them
  source_ = nullptr;

  stats.bytes = BytesDone();
  stats.slots = slots();
  stats.slot_seconds = SumSlotSeconds();
  stats.retries = std::move(retries_);
  try {
    ThrowFailure();
  } catch (const Interrupted&) {
    if (!source.IsComplete()) {  // otherwise it came too late to stop anything
      throw;
    }
  }
  return stats;
}

SlotSeconds Engine::SumSlotSeconds() {
  SlotSeconds sum;
  for (auto& w : workers_) {
    const std::lock_guard lock(w->mutex);
    sum.queue += w->io_seconds.queue;
    sum.files += w->io_seconds.files;
    sum.control += w->io_seconds.control;
    sum.data += w->data_seconds;
    sum.backoff += w->backoff_seconds;
  }
  return sum;
}

uint64_t Engine::BytesDone() const {
  uint64_t sum = 0;
  for (const auto& w : workers_) {
    sum += w->bytes;
  }
  return sum;
}

}  // namespace verbs3
