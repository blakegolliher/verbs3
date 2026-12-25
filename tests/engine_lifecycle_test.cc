// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The way of a task through the engine: every step happens once and in order,
// Ctrl-C ends a run wherever its tasks are, and nothing touches the source of a
// run that is over.  W09.02
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "cancel.h"
#include "engine.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kSize = 5000;
constexpr double kForever = 1e9;  // seconds

enum class Step { kNone, kFilling, kRequest, kDraining };

// Checks that each slot has one task at a time, whose steps come in order. One
// of the steps can take until somebody cancels it.
class StrictSource : public Source {
 public:
  StrictSource(Transfer transfer, size_t tasks, size_t slots,
               Step endless_step = Step::kNone)
      : transfer_(transfer),
        endless_step_(endless_step),
        completed_(tasks),
        slots_(slots) {}
  ~StrictSource() override { EXPECT_EQ(active_calls_, 0); }

  bool Next(Task& task, char* buffer) override {
    const Call call(*this);
    Enter(task.slot, Step::kNone, Step::kNone);
    const size_t index = next_++;
    if (index >= completed_.size()) {
      return false;
    }
    EXPECT(buffer != nullptr);
    task.req.method = transfer_ == Transfer::kUpload ? "PUT" : "GET";
    task.req.bucket = "bucket";
    task.req.key = std::to_string(index);
    task.transfer = transfer_;
    task.len = kSize;
    task.item = index;
    Enter(task.slot, Step::kNone,
          NeedsFill(index) ? Step::kFilling : Step::kRequest);
    return true;
  }
  bool NeedsFill(const Task& task) override { return NeedsFill(task.item); }
  void Fill(Task& task, char* buffer, S3Conn& control) override {
    const Call call(*this);
    std::memset(buffer, static_cast<char>(task.item), task.len);
    WaitIfEndless(Step::kFilling, control);
    Enter(task.slot, Step::kFilling, Step::kRequest);
  }
  FinishAction Finish(Task& task, const S3Response&, char*) override {
    const Call call(*this);
    const bool drain = endless_step_ == Step::kDraining || task.item % 2 == 0;
    Enter(task.slot, Step::kRequest, drain ? Step::kDraining : Step::kNone);
    if (drain) {
      return FinishAction::kDrain;
    }
    ++completed_[task.item];
    return FinishAction::kComplete;
  }
  void Drain(Task& task, char*, S3Conn& control) override {
    const Call call(*this);
    WaitIfEndless(Step::kDraining, control);
    ++completed_[task.item];
    Enter(task.slot, Step::kDraining, Step::kNone);
  }

  bool EachCompletedOnce() const {
    return std::all_of(completed_.begin(), completed_.end(),
                       [](const auto& count) { return count == 1; });
  }
  // Has a task reached the step that takes forever?
  bool Stuck() const { return stuck_; }

 private:
  class Call {
   public:
    explicit Call(StrictSource& source) : source_(source) {
      ++source_.active_calls_;
    }
    ~Call() { --source_.active_calls_; }

   private:
    StrictSource& source_;
  };

  bool NeedsFill(size_t index) const {
    return transfer_ == Transfer::kUpload &&
           (endless_step_ == Step::kFilling || index % 3 != 0);
  }
  void Enter(size_t slot, Step from, Step to) {
    EXPECT(slots_[slot].exchange(to) == from);
  }
  void WaitIfEndless(Step step, S3Conn& control) {
    if (step != endless_step_) {
      return;
    }
    stuck_ = true;
    while (!control.Cancelled()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  const Transfer transfer_;
  const Step endless_step_;
  std::vector<std::atomic<int>> completed_;  // by task
  std::vector<std::atomic<Step>> slots_;
  std::atomic<size_t> next_{0};
  std::atomic<int> active_calls_{0};
  std::atomic<bool> stuck_{false};
};

EngineConfig Config(double (*retry_delay)(int)) {
  EngineConfig config;
  config.buffers.threads = 3;
  config.buffers.concurrency = 4;
  config.buffers.request_size = kSize;
  config.retry_delay = retry_delay;
  return config;
}

// Sets `interrupted` as soon as `reached` is true. Doesn't outlive the test.
class InterruptWhen {
 public:
  explicit InterruptWhen(std::function<bool()> reached)
      : thread_([reached = std::move(reached)](const std::stop_token& stop) {
          while (!stop.stop_requested() && !reached()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          interrupted = true;
        }) {}
  ~InterruptWhen() {
    thread_.request_stop();
    thread_.join();
    interrupted = false;
  }

 private:
  std::jthread thread_;
};

void RunOnce(Engine& engine, Transfer transfer, size_t tasks) {
  StrictSource source(transfer, tasks, engine.slots());
  const RunStats stats = engine.Run(source);
  EXPECT(source.EachCompletedOnce());
  EXPECT_EQ(stats.bytes, tasks * kSize);
}

// Lets most tasks fail once or twice before they succeed, in different ways.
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
      fault.reply = StoreReply{503, {}, "", {}};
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
  Engine engine(config, Config([](int) { return 0.001; }), &nic);
  engine.OpenConnections("bucket");
  for (const bool rdma : {true, false}) {
    engine.SetTransport(rdma ? Transport::kRdma : Transport::kTcp);
    for (const Transfer transfer : {Transfer::kUpload, Transfer::kDownload}) {
      auto attempts = std::make_shared<std::vector<std::atomic<int>>>(kTasks);
      store.set_faults([attempts](const StoreRequest& request) {
        const int task = std::stoi(request.key);
        return FaultFor(task, ++(*attempts)[static_cast<size_t>(task)]);
      });
      RunOnce(engine, transfer, kTasks);
    }
  }
  EXPECT_EQ(nic.live_registrations(), engine.slots());
}

struct Cancellation {
  const char* state;
  Transfer transfer;
  Step endless_step;
  Fault fault;  // of every request
  std::function<bool(const StrictSource&, const FakeStore&)> reached;
};

std::vector<Cancellation> Cancellations() {
  Fault slow;
  slow.apply = false;
  slow.delay = std::chrono::milliseconds(300);
  Fault broken;
  broken.apply = false;
  broken.reply = StoreReply{503, {}, "", {}};
  const auto stuck = [](const StrictSource& source, const FakeStore&) {
    return source.Stuck();
  };
  const auto requested = [](const StrictSource&, const FakeStore& store) {
    return store.log().size() >=
           24;  // the first half is from OpenConnections()
  };
  return {
      {"before anything", Transfer::kUpload, Step::kNone, Fault{},
       [](const StrictSource&, const FakeStore&) { return true; }},
      {"filling", Transfer::kUpload, Step::kFilling, Fault{}, stuck},
      {"sending", Transfer::kUpload, Step::kNone, slow, requested},
      {"receiving", Transfer::kDownload, Step::kNone, slow, requested},
      {"draining", Transfer::kDownload, Step::kDraining, Fault{}, stuck},
      {"backoff", Transfer::kDownload, Step::kNone, broken, requested},
  };
}

TEST(CtrlCEndsARunInEveryState) {
  for (const bool rdma : {true, false}) {
    for (const Cancellation& c : Cancellations()) {
      FakeNic nic;
      FakeStore store(&nic);
      for (int i = 0; i < 1000; ++i) {
        store.Put(std::to_string(i), std::string(kSize, 'x'));
      }
      const S3Config config = store.Config();
      Engine engine(config, Config([](int) { return kForever; }),
                    rdma ? &nic : nullptr);
      engine.OpenConnections("bucket");
      store.set_faults([&c](const StoreRequest&) { return c.fault; });
      std::string message;
      double seconds = 0;
      {
        StrictSource source(c.transfer, 1000, engine.slots(), c.endless_step);
        const InterruptWhen interrupt([&] { return c.reached(source, store); });
        const double start = Now();
        message = testing::ErrorOf([&] { engine.Run(source); });
        seconds = Now() - start;
        EXPECT(!source.EachCompletedOnce());
      }
      EXPECT_EQ(std::string(c.state) + ": " + message,
                std::string(c.state) + ": interrupted");
      EXPECT(seconds < 2);
      if (c.endless_step == Step::kFilling) {
        EXPECT_EQ(store.Count("PUT"), 0u);  // of buffers that are half full
      }
      if (c.fault.delay.count() > 0) {
        // The server had tokens for all of the buffers.
        EXPECT_EQ(nic.live_registrations(), 0u);
      }

      store.set_faults(nullptr);
      RunOnce(engine, Transfer::kUpload, 100);
      RunOnce(engine, Transfer::kDownload, 100);
      EXPECT_EQ(nic.live_registrations(), rdma ? engine.slots() : 0u);
    }
  }
}

// Uploads some objects, one after the other, and notes which of them the engine
// leaves in doubt.
class DoubtfulUploads : public Source {
 public:
  explicit DoubtfulUploads(size_t tasks) : tasks_(tasks) {}
  bool Next(Task& task, char*) override {
    task.item = next_++;
    task.req.method = "PUT";
    task.req.bucket = "bucket";
    task.req.key = std::to_string(task.item);
    task.transfer = Transfer::kUpload;
    task.len = kSize;
    return task.item < tasks_;
  }
  void Abandoned(const Task& task) override { doubtful.push_back(task.item); }

  std::vector<size_t> doubtful;

 private:
  const size_t tasks_;
  size_t next_ = 0;
};

EngineConfig OneSlot(double (*retry_delay)(int)) {
  EngineConfig config = Config(retry_delay);
  config.buffers.threads = 1;
  config.buffers.concurrency = 1;
  return config;
}

double InterruptAndWait(int) {
  interrupted = true;
  return kForever;
}

// W10.04: only what the server may have done is in doubt when a run ends early.
TEST(TasksWithoutAClearResultAreAbandoned) {
  Fault refused;
  refused.apply = false;
  refused.reply = StoreReply{403, {}, "", {}};
  Fault busy = refused;
  busy.reply->status = 503;
  Fault no_answer;
  no_answer.answer = false;
  Fault incomplete;
  incomplete.reply = StoreReply{200, {{"x-amz-rdma-reply", "500"}}, "", {}};
  const auto again = [](int) { return 0.001; };
  struct Case {
    const char* name;
    std::vector<Fault> answers;  // in this order, with one request at a time
    double (*retry_delay)(int);
    std::vector<size_t> doubtful;
  };
  for (const Case& c : {
           Case{"refused", {refused}, again, {}},
           Case{"busy, then Ctrl-C", {busy}, InterruptAndWait, {}},
           Case{"no answer, then Ctrl-C", {no_answer}, InterruptAndWait, {0}},
           Case{"incomplete, then Ctrl-C", {incomplete}, InterruptAndWait, {0}},
           Case{"no answer, then refused", {no_answer, refused}, again, {0}},
           Case{"the second succeeds, the next task fails",
                {no_answer, Fault{}, refused},
                again,
                {}},
       }) {
    FakeNic nic;
    FakeStore store(&nic);
    auto next = std::make_shared<std::atomic<size_t>>(0);
    store.set_faults([next, answers = c.answers](const StoreRequest&) {
      return answers.at((*next)++);
    });
    const S3Config s3 = store.Config();
    Engine engine(s3, OneSlot(c.retry_delay), &nic);
    DoubtfulUploads source(2);
    EXPECT(!testing::ErrorOf([&] { engine.Run(source); }).empty());
    interrupted = false;
    EXPECT_EQ(
        std::string(c.name) + ": " + std::to_string(source.doubtful.size()),
        std::string(c.name) + ": " + std::to_string(c.doubtful.size()));
    EXPECT(source.doubtful == c.doubtful);
  }
}

TEST(RequestsThatNeverLeftAreNotAbandoned) {
  FakeNic nic;
  S3Config nobody;
  {
    const FakeStore store;
    nobody = store.Config();
  }
  Engine engine(nobody, OneSlot(InterruptAndWait), &nic);
  DoubtfulUploads source(1);
  EXPECT_ERROR(engine.Run(source), "interrupted");
  interrupted = false;
  EXPECT(source.doubtful.empty());
}

TEST(RunningRequestsAreAbandoned) {
  Fault slow;
  slow.delay = std::chrono::milliseconds(300);
  FakeNic nic;
  FakeStore store(&nic);
  store.set_faults([slow](const StoreRequest&) { return slow; });
  const S3Config s3 = store.Config();
  Engine engine(s3, OneSlot([](int) { return kForever; }), &nic);
  DoubtfulUploads source(1);
  const InterruptWhen interrupt([&] { return store.Count("PUT") == 1; });
  EXPECT_ERROR(engine.Run(source), "interrupted");
  EXPECT(source.doubtful == std::vector<size_t>{0});
}

// Work without payloads needs no buffers, even if a failed run gave them up.
class DeleteSource : public Source {
 public:
  bool UsesBuffers() const override { return false; }
  bool Next(Task& task, char*) override {
    task.req.method = "DELETE";
    task.req.bucket = "bucket";
    task.req.key = std::to_string(next_++);
    return next_ <= 50;
  }

 private:
  std::atomic<size_t> next_{0};
};

TEST(CleaningUpNeedsNoBuffersAndIgnoresCtrlC) {
  FakeNic nic;
  FakeStore store(&nic);
  Fault broken;
  broken.reply = StoreReply{403, {}, "", {}};
  store.set_faults([broken](const StoreRequest&) { return broken; });
  const S3Config config = store.Config();
  Engine engine(config, Config(RetryDelay), &nic);
  {
    StrictSource source(Transfer::kUpload, 1000, engine.slots());
    EXPECT_ERROR(engine.Run(source), "HTTP 403");
  }
  EXPECT(nic.live_registrations() < engine.slots());
  EXPECT(!store.objects().empty());
  store.set_faults(nullptr);

  const InterruptWhen interrupt([] { return true; });
  while (!interrupted) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  nic.registrations_until_failure = 0;
  DeleteSource source;
  engine.CleanUp(source, 60);
  EXPECT(store.objects().empty());
}

TEST(CleaningUpEndsAfterItsTime) {
  FakeStore store;
  Fault broken;
  broken.reply = StoreReply{503, {}, "", {}};
  store.set_faults([broken](const StoreRequest&) { return broken; });
  const S3Config config = store.Config();
  Engine engine(config, Config([](int) { return kForever; }), nullptr);
  DeleteSource source;
  const double start = Now();
  EXPECT_ERROR(engine.CleanUp(source, 0.2), "not enough time");
  EXPECT(Now() - start < 2);
}

}  // namespace
}  // namespace verbs3
