// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The way of a task through the engine: every step happens once and in order,
// Ctrl-C ends a run wherever its tasks are, and nothing touches the source of a
// run that is over.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "cancel.h"
#include "engine.h"
#include "protocol.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "source.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kSize = 5000;
// In seconds.
constexpr double kForever = 1.0e9;

// Returns as soon as `condition` returns true.
void WaitUntil(const std::function<bool()>& condition) {
  while (!condition()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

double RetryAlmostAtOnce(int /*failures*/) { return 0.001; }
double NeverRetry(int /*failures*/) { return kForever; }

// What a slot is busy with.
enum class Step { kNone, kFilling, kRequest, kDraining };

// Checks that each slot has one task at a time, whose steps come in order. One
// of the steps can take until somebody cancels it.
class StrictSource : public Source {
 public:
  StrictSource(Direction direction, size_t tasks, size_t slots,
               Step endless_step = Step::kNone)
      : direction_(direction),
        endless_step_(endless_step),
        completed_(tasks),
        slots_(slots) {}
  StrictSource(const StrictSource&) = delete;
  StrictSource& operator=(const StrictSource&) = delete;
  ~StrictSource() override { EXPECT_EQ(active_calls_.load(), 0); }

  bool Next(Task& task, char* buffer) override {
    const Call call(&active_calls_);
    ChangeStep(task.slot, Step::kNone, Step::kNone);
    const size_t index = next_++;
    if (index >= completed_.size()) {
      return false;
    }
    EXPECT(buffer != nullptr);
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(index);
    task.direction = direction_;
    task.size = kSize;
    task.item = index;
    ChangeStep(task.slot, Step::kNone,
               NeedsFill(index) ? Step::kFilling : Step::kRequest);
    return true;
  }
  bool NeedsFill(const Task& task) const override {
    return NeedsFill(task.item);
  }
  void Fill(Task& task, char* buffer, S3Connection& control) override {
    const Call call(&active_calls_);
    std::memset(buffer, static_cast<char>(task.item), task.size);
    WaitIfEndless(Step::kFilling, control);
    ChangeStep(task.slot, Step::kFilling, Step::kRequest);
  }
  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* /*buffer*/) override {
    const Call call(&active_calls_);
    const bool drain = endless_step_ == Step::kDraining || task.item % 2 == 0;
    ChangeStep(task.slot, Step::kRequest,
               drain ? Step::kDraining : Step::kNone);
    if (drain) {
      return FinishAction::kDrain;
    }
    ++completed_[task.item];
    return FinishAction::kComplete;
  }
  void Drain(Task& task, char* /*buffer*/, S3Connection& control) override {
    const Call call(&active_calls_);
    WaitIfEndless(Step::kDraining, control);
    ++completed_[task.item];
    ChangeStep(task.slot, Step::kDraining, Step::kNone);
  }

  bool EachCompletedOnce() const {
    return std::all_of(completed_.begin(), completed_.end(),
                       [](const auto& count) { return count == 1; });
  }
  // Returns true if a task has reached the step that takes forever.
  bool IsStuck() const { return is_stuck_; }

 private:
  // Counts a call as active while it exists.
  class Call {
   public:
    explicit Call(std::atomic<int>* active_calls)
        : active_calls_(*active_calls) {
      ++active_calls_;
    }
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;
    ~Call() { --active_calls_; }

   private:
    std::atomic<int>& active_calls_;
  };

  // Every third upload has no Fill().
  bool NeedsFill(size_t index) const {
    return direction_ == Direction::kUpload &&
           (endless_step_ == Step::kFilling || index % 3 != 0);
  }
  // Notes the next step of the slot. The one before it must have been `from`.
  void ChangeStep(size_t slot, Step from, Step to) {
    EXPECT(slots_[slot].exchange(to) == from);
  }
  // If this is the step that takes forever, waits until somebody cancels it.
  void WaitIfEndless(Step step, S3Connection& control) {
    if (step != endless_step_) {
      return;
    }
    is_stuck_ = true;
    WaitUntil([&control] { return control.Cancelled(); });
  }

  const Direction direction_;
  const Step endless_step_;
  // How often each task was completed.
  std::vector<std::atomic<int>> completed_;
  std::vector<std::atomic<Step>> slots_;
  std::atomic<size_t> next_{0};
  std::atomic<int> active_calls_{0};
  std::atomic<bool> is_stuck_{false};
};

// Returns a configuration with this function and so many slots.
EngineConfig MakeConfig(double (*retry_delay)(int), int threads = 3,
                        int concurrency = 4) {
  EngineConfig config;
  config.buffer_plan.threads = threads;
  config.buffer_plan.concurrency = concurrency;
  config.buffer_plan.request_size = kSize;
  config.retry_delay = retry_delay;
  return config;
}

// Sets `interrupted` as soon as `reached` returns true, and clears it at the
// end.
class InterruptWhen {
 public:
  explicit InterruptWhen(std::function<bool()> reached)
      : thread_([reached = std::move(reached)](const std::stop_token& stop) {
          while (!stop.stop_requested() && !reached()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          interrupted = true;
        }) {}
  InterruptWhen(const InterruptWhen&) = delete;
  InterruptWhen& operator=(const InterruptWhen&) = delete;
  ~InterruptWhen() {
    thread_.request_stop();
    thread_.join();
    interrupted = false;
  }

 private:
  std::jthread thread_;
};

// Runs so many tasks, and checks that each is done once.
void ExpectCompleteRun(Engine& engine, Direction direction, size_t tasks) {
  StrictSource source(direction, tasks, engine.slots());
  const RunStats stats = engine.Run(source);
  EXPECT(source.EachCompletedOnce());
  EXPECT_EQ(stats.bytes, tasks * kSize);
}

// Returns what happens to this attempt of a task: most fail once or twice
// before they succeed, in different ways.
Fault FaultFor(int task, int attempt) {
  Fault fault;
  if (attempt > 1 + task % 2) {
    return fault;
  }
  switch ((task + attempt) % 4) {
    case 0:
      fault.answer = false;
      break;
    case 1:
      fault.reply = EmptyReply(503);
      break;
    case 2:
      fault.rdma_bytes = 10;
      break;
    default:
      fault.delay = std::chrono::milliseconds(task % 5);
  }
  return fault;
}

TEST(NoStepIsLostOrRepeated) {
  constexpr size_t kTasks = 600;
  FakeNic nic;
  FakeStore store(&nic);
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(RetryAlmostAtOnce), &nic);
  engine.OpenConnections("bucket");
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    engine.SetTransport(transport);
    for (const Direction direction :
         {Direction::kUpload, Direction::kDownload}) {
      auto attempts = std::make_shared<std::vector<std::atomic<int>>>(kTasks);
      store.set_faults([attempts](const StoreRequest& request) {
        const int task = std::stoi(request.key);
        return FaultFor(task, ++(*attempts)[static_cast<size_t>(task)]);
      });
      ExpectCompleteRun(engine, direction, kTasks);
    }
  }
  EXPECT_EQ(nic.live_registrations(), engine.slots());
}

// A state in which Ctrl-C comes.
struct Cancellation {
  const char* state = "";
  Direction direction = Direction::kNone;
  Step endless_step = Step::kNone;
  // Of every request.
  Fault fault;
  // Returns true as soon as the engine is in that state. Without this function,
  // Ctrl-C comes before the run.
  std::function<bool(const StrictSource&, const FakeStore&)> is_reached;
};

// Returns all states that a run goes through.
std::vector<Cancellation> Cancellations() {
  Fault slow;
  slow.apply = false;
  slow.delay = std::chrono::milliseconds(300);
  Fault broken;
  broken.apply = false;
  broken.reply = EmptyReply(503);
  const auto stuck = [](const StrictSource& source,
                        const FakeStore& /*store*/) {
    return source.IsStuck();
  };
  const auto requested = [](const StrictSource& /*source*/,
                            const FakeStore& store) {
    // The first 12 come from OpenConnections().
    return store.log().size() >= 24;
  };
  return {
      {"before anything", Direction::kUpload, Step::kNone, Fault{}, nullptr},
      {"filling", Direction::kUpload, Step::kFilling, Fault{}, stuck},
      {"sending", Direction::kUpload, Step::kNone, slow, requested},
      {"receiving", Direction::kDownload, Step::kNone, slow, requested},
      {"draining", Direction::kDownload, Step::kDraining, Fault{}, stuck},
      {"backoff", Direction::kDownload, Step::kNone, broken, requested},
  };
}

// Cancels one run, and checks that it ends soon and says why.
void ExpectInterruption(const Cancellation& cancellation, Engine& engine,
                        FakeStore& store) {
  // The cancellation outlives the store.
  store.set_faults([&cancellation](const StoreRequest& /*request*/) {
    return cancellation.fault;
  });
  StrictSource source(cancellation.direction, /*tasks=*/1000, engine.slots(),
                      cancellation.endless_step);
  const InterruptWhen interrupt([&] {
    return !cancellation.is_reached || cancellation.is_reached(source, store);
  });
  if (!cancellation.is_reached) {
    WaitUntil([] { return interrupted.load(); });
  }
  const double start = Now();
  const std::string error = testing::ErrorOf([&] { engine.Run(source); });
  EXPECT_LT(Now() - start, 2);
  EXPECT(!source.EachCompletedOnce());
  const std::string state = cancellation.state;
  EXPECT_EQ(state + ": " + error, state + ": interrupted");
  if (cancellation.endless_step == Step::kFilling) {
    // Their buffers are only half full.
    EXPECT_EQ(store.Count("PUT"), 0U);
  }
}

// Cancels a run in this state, and checks that nothing is left over from it.
void ExpectCancellation(const Cancellation& cancellation, Transport transport) {
  FakeNic nic;
  FakeStore store(&nic);
  for (int i = 0; i < 1000; ++i) {
    store.Put(std::to_string(i), std::string(kSize, 'x'));
  }
  const S3Config config = store.Config();
  const bool uses_rdma = transport == Transport::kRdma;
  Engine engine(&config, MakeConfig(NeverRetry), uses_rdma ? &nic : nullptr);
  engine.OpenConnections("bucket");
  ExpectInterruption(cancellation, engine, store);
  if (cancellation.fault.delay.count() > 0) {
    // The server had tokens for all of the buffers.
    EXPECT_EQ(nic.live_registrations(), 0U);
  }

  // The engine is as good as new.
  store.set_faults(nullptr);
  ExpectCompleteRun(engine, Direction::kUpload, 100);
  ExpectCompleteRun(engine, Direction::kDownload, 100);
  EXPECT_EQ(nic.live_registrations(), uses_rdma ? engine.slots() : 0U);
}

TEST(CtrlCEndsARunInEveryState) {
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    for (const Cancellation& cancellation : Cancellations()) {
      ExpectCancellation(cancellation, transport);
    }
  }
}

// Uploads some objects from one worker thread, and notes which of them the
// engine leaves in doubt.
class DoubtfulUploads : public Source {
 public:
  // `on_success` runs in Finish(), if there is one.
  explicit DoubtfulUploads(size_t tasks,
                           std::function<void()> on_success = nullptr)
      : tasks_(tasks), on_success_(std::move(on_success)) {}

  bool Next(Task& task, char* /*buffer*/) override {
    task.item = next_++;
    task.request.method = "PUT";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(task.item);
    task.direction = Direction::kUpload;
    task.size = kSize;
    return task.item < tasks_;
  }
  FinishAction Finish(Task& /*task*/, const S3Response& /*response*/,
                      char* /*buffer*/) override {
    if (on_success_) {
      on_success_();
    }
    return FinishAction::kComplete;
  }
  void AttemptEnded(const Task& /*task*/, const S3Response& response) override {
    attempts_.push_back(Classify(response));
  }
  void Abandoned(const Task& task) override { doubtful_.push_back(task.item); }

  const std::vector<size_t>& doubtful() const { return doubtful_; }
  // Returns the answers to all attempts, in the order of their ends.
  const std::vector<Answer>& attempts() const { return attempts_; }

 private:
  const size_t tasks_;
  const std::function<void()> on_success_;
  size_t next_ = 0;
  std::vector<size_t> doubtful_;
  std::vector<Answer> attempts_;
};

// A pause between two attempts that Ctrl-C ends.
double InterruptAndWait(int /*failures*/) {
  interrupted = true;
  return kForever;
}

// How two uploads end, one after the other, and which of them is in doubt then.
struct DoubtCase {
  const char* name = "";
  // In this order, with one request at a time.
  std::vector<Fault> answers;
  double (*retry_delay)(int) = nullptr;
  std::vector<size_t> doubtful;
  std::vector<Answer> attempts;
};

// Returns the cases that differ.
std::vector<DoubtCase> DoubtCases() {
  Fault refused;
  refused.apply = false;
  refused.reply = EmptyReply(403);
  Fault busy;
  busy.apply = false;
  busy.reply = EmptyReply(503);
  Fault no_answer;
  no_answer.answer = false;
  Fault incomplete;
  incomplete.reply = EmptyReply(200);
  incomplete.reply->headers = {{"x-amz-rdma-reply", "500"}};
  return {
      {"refused", {refused}, RetryAlmostAtOnce, {}, {Answer::kPermanentError}},
      {"busy, then Ctrl-C",
       {busy},
       InterruptAndWait,
       {},
       {Answer::kTransientError}},
      {"no answer, then Ctrl-C",
       {no_answer},
       InterruptAndWait,
       {0},
       {Answer::kUnclear}},
      {"incomplete, then Ctrl-C",
       {incomplete},
       InterruptAndWait,
       {0},
       {Answer::kSuccess}},
      {"no answer, then refused",
       {no_answer, refused},
       RetryAlmostAtOnce,
       {0},
       {Answer::kUnclear, Answer::kPermanentError}},
      {"the second succeeds, the next task fails",
       {no_answer, Fault{}, refused},
       RetryAlmostAtOnce,
       {},
       {Answer::kUnclear, Answer::kSuccess, Answer::kPermanentError}},
  };
}

// Only what the server may have done is in doubt when a run ends early.
TEST(TasksWithoutAClearResultAreAbandoned) {
  for (const DoubtCase& test_case : DoubtCases()) {
    std::atomic<size_t> next{0};
    FakeNic nic;
    FakeStore store(&nic);
    store.set_faults([&](const StoreRequest& /*request*/) {
      return test_case.answers.at(next++);
    });
    const S3Config s3 = store.Config();
    Engine engine(
        &s3,
        MakeConfig(test_case.retry_delay, /*threads=*/1, /*concurrency=*/1),
        &nic);
    DoubtfulUploads source(/*tasks=*/2);
    EXPECT(!testing::ErrorOf([&] { engine.Run(source); }).empty());
    interrupted = false;
    const std::string name = test_case.name;
    EXPECT_EQ(name + ": " + std::to_string(source.doubtful().size()),
              name + ": " + std::to_string(test_case.doubtful.size()));
    EXPECT(source.doubtful() == test_case.doubtful);
    EXPECT(source.attempts() == test_case.attempts);
  }
}

TEST(RequestsThatNeverLeftAreNotAbandoned) {
  FakeNic nic;
  const ClosedPort nobody;
  const S3Config s3 = nobody.Config();
  Engine engine(&s3,
                MakeConfig(InterruptAndWait, /*threads=*/1, /*concurrency=*/1),
                &nic);
  DoubtfulUploads source(/*tasks=*/1);
  EXPECT_ERROR(engine.Run(source), "interrupted");
  interrupted = false;
  EXPECT(source.doubtful().empty());
  EXPECT(source.attempts() == std::vector<Answer>{Answer::kTransientError});
}

// Two uploads that get no answer until this is destroyed.
class RunningUploads {
 public:
  RunningUploads()
      : store_(&nic_),
        s3_(store_.Config()),
        engine_(&s3_, MakeConfig(NeverRetry, /*threads=*/1, /*concurrency=*/2),
                &nic_),
        source_(/*tasks=*/2) {
    store_.set_faults([this](const StoreRequest& /*request*/) {
      WaitUntil([this] { return is_over_.load(); });
      return Fault{};
    });
  }
  RunningUploads(const RunningUploads&) = delete;
  RunningUploads& operator=(const RunningUploads&) = delete;
  ~RunningUploads() { is_over_ = true; }

  FakeNic& nic() { return nic_; }
  Engine& engine() { return engine_; }
  const DoubtfulUploads& source() const { return source_; }

  // Runs the uploads until the server has both, and then interrupts them.
  void RunAndInterrupt() {
    const InterruptWhen interrupt([this] { return store_.Count("PUT") == 2; });
    EXPECT_ERROR(engine_.Run(source_), "interrupted");
  }

 private:
  std::atomic<bool> is_over_{false};
  FakeNic nic_;
  FakeStore store_;
  const S3Config s3_;
  Engine engine_;
  DoubtfulUploads source_;
};

TEST(RunningRequestsAreAbandoned) {
  RunningUploads uploads;
  uploads.RunAndInterrupt();
  EXPECT(uploads.source().doubtful() == (std::vector<size_t>{0, 1}));
  EXPECT(uploads.source().attempts() ==
         (std::vector<Answer>{Answer::kUnclear, Answer::kUnclear}));
}

TEST(RequestsAreAbandonedAlsoIfTheirBufferCannotBeRevoked) {
  RunningUploads uploads;
  uploads.nic().set_revocations_until_failure(0);
  uploads.RunAndInterrupt();
  EXPECT_EQ(uploads.nic().revocations_until_failure(), -1);  // It did fail.
  EXPECT(uploads.source().doubtful() == (std::vector<size_t>{0, 1}));
}

// Has no task, and counts those that the engine says it abandoned.
class BrokenSource : public Source {
 public:
  bool Next(Task& /*task*/, char* /*buffer*/) override {
    throw Error("no task");
  }
  void Abandoned(const Task& /*task*/) override { ++abandoned_; }

  int abandoned() const { return abandoned_; }

 private:
  int abandoned_ = 0;
};

TEST(TasksAreAbandonedToTheirOwnSourceOnly) {
  RunningUploads uploads;
  uploads.RunAndInterrupt();
  BrokenSource next;
  EXPECT_ERROR(uploads.engine().Run(next), "no task");
  EXPECT_EQ(next.abandoned(), 0);
}

// When a refusal ends the run, other answers can be there already.
TEST(AnswersThatCameTogetherAllCount) {
  constexpr int kUploads = 6;
  std::atomic<bool> engine_is_busy{false};
  FakeNic nic;
  FakeStore store(&nic);
  store.set_faults([&](const StoreRequest& request) {
    // The first answer comes after all requests, and the others after that.
    WaitUntil([&] {
      return request.key == "0" ? store.Count("PUT") == kUploads
                                : engine_is_busy.load();
    });
    Fault fault;
    if (request.key == "1" || request.key == "2" || request.key == "3") {
      fault.apply = false;
      fault.reply = EmptyReply(403);
    }
    fault.answer = request.key != "4";
    return fault;
  });
  const S3Config s3 = store.Config();
  Engine engine(&s3,
                MakeConfig(NeverRetry, /*threads=*/1, /*concurrency=*/kUploads),
                &nic);
  // The first upload keeps the engine from looking at the other answers until
  // all of them have arrived.
  DoubtfulUploads source(kUploads, [&] {
    engine_is_busy = true;
    WaitUntil([&] { return store.answered() >= kUploads; });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  });
  EXPECT_ERROR(engine.Run(source), "HTTP 403");
  EXPECT(source.doubtful() == std::vector<size_t>{4});
}

// Deletes the first objects of StrictSource. That needs no buffers.
class DeleteSource : public Source {
 public:
  bool UsesBuffers() const override { return false; }
  bool Next(Task& task, char* /*buffer*/) override {
    const size_t index = next_++;
    task.request.method = "DELETE";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(index);
    return index < kObjects;
  }

 private:
  // More than the engine starts to upload before it notices the first refusal.
  static constexpr size_t kObjects = 50;

  std::atomic<size_t> next_{0};
};

// A failed run may have given up its buffers.
TEST(CleaningUpNeedsNoBuffersAndIgnoresCtrlC) {
  FakeNic nic;
  FakeStore store(&nic);
  Fault broken;
  broken.reply = EmptyReply(403);
  store.set_faults(
      [broken](const StoreRequest& /*request*/) { return broken; });
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(RetryDelay), &nic);
  {
    StrictSource source(Direction::kUpload, 1000, engine.slots());
    EXPECT_ERROR(engine.Run(source), "HTTP 403");
  }
  EXPECT(nic.live_registrations() < engine.slots());
  EXPECT(!store.objects().empty());
  store.set_faults(nullptr);

  const InterruptWhen interrupt([] { return true; });
  WaitUntil([] { return interrupted.load(); });
  nic.set_registrations_until_failure(0);
  DeleteSource source;
  engine.CleanUp(source, /*seconds=*/60);
  EXPECT(store.objects().empty());
}

TEST(CleaningUpEndsAfterItsTime) {
  FakeStore store;
  Fault broken;
  broken.reply = EmptyReply(503);
  store.set_faults(
      [broken](const StoreRequest& /*request*/) { return broken; });
  const S3Config config = store.Config();
  Engine engine(&config, MakeConfig(NeverRetry), nullptr);
  DeleteSource source;
  const double start = Now();
  EXPECT_ERROR(engine.CleanUp(source, /*seconds=*/0.2), "not enough time");
  EXPECT_LT(Now() - start, 2);
}

}  // namespace
}  // namespace verbs3
