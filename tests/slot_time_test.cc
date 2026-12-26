// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the engine says that the time of its slots went. Each test delays one
// thing, and exactly that number has to grow.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "engine.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "source.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// The same time twice.
constexpr auto kSleep = std::chrono::milliseconds(60);
constexpr double kDelaySeconds = std::chrono::duration<double>(kSleep).count();
constexpr size_t kTasks = 4;

using FillFunction = std::function<void(S3Connection&)>;

// Uploads whose Fill() does what a test wants.
class Uploads : public Source {
 public:
  explicit Uploads(FillFunction on_fill, size_t tasks = kTasks)
      : on_fill_(std::move(on_fill)), tasks_(tasks) {}

  bool Next(Task& task, char* /*buffer*/) override {
    const size_t index = next_++;
    task.request.method = "PUT";
    task.request.bucket = "bucket";
    task.request.key = "data" + std::to_string(index);
    task.direction = Direction::kUpload;
    task.size = 100;
    return index < tasks_;
  }
  bool NeedsFill(const Task& /*task*/) const override { return true; }
  void Fill(Task& /*task*/, char* /*buffer*/, S3Connection& control) override {
    on_fill_(control);
  }

 private:
  const FillFunction on_fill_;
  const size_t tasks_;
  std::atomic<size_t> next_{0};
};

// What the engine and the store do in a run.
struct Setting {
  FillFunction on_fill = [](S3Connection& /*control*/) {};
  FaultPlan faults;
  double (*retry_delay)(int) = [](int /*failures*/) { return 0.0; };
  int slots = 1;
  size_t tasks = kTasks;
};

// Uploads with one worker, and returns where the time went.
RunStats Run(const Setting& setting) {
  FakeStore store;
  store.set_faults(setting.faults);
  EngineConfig config;
  config.buffer_plan.threads = 1;
  config.buffer_plan.concurrency = setting.slots;
  config.buffer_plan.request_size = 100;
  config.retry_delay = setting.retry_delay;
  const S3Config s3 = store.Config();
  Engine engine(&s3, config, nullptr);
  Uploads source(setting.on_fill, setting.tasks);
  return engine.Run(source);
}

// Checks what has to be right on any machine: `expected` is at least `seconds`,
// and all parts together aren't more than the whole. Returns true if `expected`
// also is about `seconds`, and all other parts are far below that.
bool IsOnly(const RunStats& stats, double SlotSeconds::* expected,
            double seconds) {
  bool is_only = true;
  double sum = 0;
  for (double SlotSeconds::* const part :
       {&SlotSeconds::queue, &SlotSeconds::files, &SlotSeconds::control,
        &SlotSeconds::data, &SlotSeconds::backoff}) {
    const double measured = stats.slot_seconds.*part;
    sum += measured;
    if (part == expected) {
      EXPECT_GE(measured, seconds);
    }
    is_only =
        is_only && measured < (part == expected ? 2 * seconds : seconds / 2);
  }
  EXPECT_LT(sum, stats.seconds * static_cast<double>(stats.slots) + 0.001);
  return is_only;
}

// Checks that the time of such a run goes into `expected`, which takes this
// many seconds. A busy machine makes everything slower, so one run of several
// has to show it. Returns its numbers.
RunStats ExpectOnly(const std::function<Setting()>& make_setting,
                    double SlotSeconds::* expected, double seconds) {
  constexpr int kMaxRuns = 5;
  for (int i = 1;; ++i) {
    const RunStats stats = Run(make_setting());
    const bool is_only = IsOnly(stats, expected, seconds);
    if (is_only || i == kMaxRuns) {
      EXPECT_OR_SAY(is_only,
                    "too much time went elsewhere:\n" + SlotTimeText(stats));
      return stats;
    }
  }
}

TEST(ReadingFilesIsCounted) {
  Setting setting;
  setting.on_fill = [](S3Connection& /*control*/) {
    std::this_thread::sleep_for(kSleep);
  };
  ExpectOnly([&] { return setting; }, &SlotSeconds::files,
             kTasks * kDelaySeconds);
}

TEST(ControlRequestsAreCounted) {
  Setting setting;
  setting.on_fill = [](S3Connection& control) {
    S3Request request;
    request.method = "HEAD";
    request.bucket = "bucket";
    request.key = "control";
    control.Run(request);
    control.Pause(kDelaySeconds /
                  2);  // Between two attempts of such a request.
  };
  setting.faults = [](const StoreRequest& request) {
    Fault fault;
    if (request.method == "HEAD") {
      fault.delay = kSleep / 2;
    }
    return fault;
  };
  ExpectOnly([&] { return setting; }, &SlotSeconds::control,
             kTasks * kDelaySeconds);
}

TEST(DataRequestsAreCounted) {
  Setting setting;
  setting.faults = [](const StoreRequest& /*request*/) {
    Fault fault;
    fault.delay = kSleep;
    return fault;
  };
  ExpectOnly([&] { return setting; }, &SlotSeconds::data,
             kTasks * kDelaySeconds);
}

TEST(PausesBeforeAnotherAttemptAreCounted) {
  const auto make_setting = [] {
    Setting setting;
    setting.tasks = 1;
    setting.retry_delay = [](int /*failures*/) { return kDelaySeconds; };
    const auto failures = std::make_shared<std::atomic<int>>(3);
    setting.faults = [failures](const StoreRequest& /*request*/) {
      Fault fault;
      if ((*failures)-- > 0) {
        fault.reply = EmptyReply(503);
      }
      return fault;
    };
    return setting;
  };
  const RunStats stats =
      ExpectOnly(make_setting, &SlotSeconds::backoff, 3 * kDelaySeconds);
  EXPECT_EQ(stats.retries.requests, 1U);
  EXPECT_EQ(stats.retries.retries, 3U);
}

TEST(WaitingForAnIoThreadIsCounted) {
  // There are 16 I/O threads at most. So half of these slots have to wait
  // while the others read their files. That takes much longer than 32 requests
  // on a busy machine.
  constexpr int kSlots = 32;
  constexpr int kWaitingSlots = kSlots / 2;
  static constexpr double kReadSeconds = 0.4;
  Setting setting;
  setting.slots = kSlots;
  setting.tasks = kSlots;
  setting.on_fill = [](S3Connection& /*control*/) {
    std::this_thread::sleep_for(std::chrono::duration<double>(kReadSeconds));
  };
  const RunStats stats = Run(setting);
  EXPECT_EQ(stats.slots, 32U);
  EXPECT_GE(stats.slot_seconds.queue, kWaitingSlots * kReadSeconds * 0.9);
  EXPECT_GE(stats.slot_seconds.files, kSlots * kReadSeconds);
  EXPECT_LT(stats.slot_seconds.data, kWaitingSlots * kReadSeconds);
}

TEST(RunsDoNotAddUp) {
  const FakeStore store;
  EngineConfig config;
  config.buffer_plan.request_size = 100;
  const S3Config s3 = store.Config();
  Engine engine(&s3, config, nullptr);
  Uploads slow(
      [](S3Connection& /*control*/) { std::this_thread::sleep_for(kSleep); });
  EXPECT_GE(engine.Run(slow).slot_seconds.files, kTasks * kDelaySeconds);
  Uploads fast([](S3Connection& /*control*/) {});
  EXPECT_LT(engine.Run(fast).slot_seconds.files, kTasks * kDelaySeconds);
}

// Uploads with something to do on an I/O thread after each request.
class UploadsWithDrain : public Uploads {
 public:
  UploadsWithDrain() : Uploads([](S3Connection& /*control*/) {}) {}

  FinishAction Finish(Task& /*task*/, const S3Response& /*response*/,
                      char* /*buffer*/) override {
    return FinishAction::kDrain;
  }
  void Drain(Task& /*task*/, char* /*buffer*/,
             S3Connection& /*control*/) override {}
};

// A worker that waits for events does that for 0.05 s. After its last task
// there is nothing to wait for. A busy machine can make one run slow, but not
// all.
TEST(RunsEndWithTheirLastTask) {
  const FakeStore store;
  EngineConfig config;
  config.buffer_plan.threads = 1;
  config.buffer_plan.request_size = 100;
  const S3Config s3 = store.Config();
  Engine engine(&s3, config, nullptr);
  double fastest = 1;
  for (int i = 0; i < 20 && fastest >= 0.04; ++i) {
    UploadsWithDrain source;
    fastest = std::min(fastest, engine.Run(source).seconds);
  }
  EXPECT_LT(fastest, 0.04);
}

TEST(TextHasItsUnitAndDenominator) {
  RunStats stats;
  stats.slots = 16;
  stats.seconds = 2;
  // Of 32, which is the time of all slots.
  stats.slot_seconds = {
      .queue = 8, .files = 4, .control = 2, .data = 12, .backoff = 1};
  const std::string text = SlotTimeText(stats);
  for (const char* line :
       {"16 request slots", "average over 2.00 s", " 4.00  waited for an I/O",
        " 2.00  read or wrote files", " 1.00  made control requests",
        " 6.00  moved data", " 0.50  waited before another attempt",
        " 2.50  had nothing to do"}) {
    EXPECT_CONTAINS(text, line);
  }
  EXPECT_EQ(SlotTimeText(RunStats{}), "");
}

}  // namespace
}  // namespace verbs3
