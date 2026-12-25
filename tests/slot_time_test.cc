// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the engine says that the time of its slots went. Each test delays one
// thing, and exactly that number has to grow.  W17.02
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>

#include "engine.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr double kDelay = 0.06;
constexpr auto kSleep = std::chrono::milliseconds(60);
constexpr size_t kTasks = 4;

// Uploads whose Fill() does what a test wants
class Uploads : public Source {
 public:
  explicit Uploads(std::function<void(S3Conn&)> on_fill, size_t tasks = kTasks)
      : on_fill_(std::move(on_fill)), tasks_(tasks) {}

  bool Next(Task& task, char*) override {
    const size_t i = next_++;
    task.req.method = "PUT";
    task.req.bucket = "bucket";
    task.req.key = "data" + std::to_string(i);
    task.transfer = Transfer::kUpload;
    task.len = 100;
    return i < tasks_;
  }
  bool NeedsFill(const Task&) override { return true; }
  void Fill(Task&, char*, S3Conn& control) override { on_fill_(control); }

 private:
  const std::function<void(S3Conn&)> on_fill_;
  const size_t tasks_;
  std::atomic<size_t> next_{0};
};

struct Setting {
  std::function<void(S3Conn&)> on_fill = [](S3Conn&) {};
  std::function<Fault(const StoreRequest&)> faults;
  double (*retry_delay)(int) = [](int) { return 0.0; };
  int slots = 1;
  size_t tasks = kTasks;
};

RunStats Run(const Setting& setting) {
  FakeStore store;
  store.set_faults(setting.faults);
  EngineConfig config;
  config.buffers.threads = 1;
  config.buffers.concurrency = setting.slots;
  config.buffers.request_size = 100;
  config.retry_delay = setting.retry_delay;
  const S3Config s3 = store.Config();
  Engine engine(s3, config, nullptr);
  Uploads source(setting.on_fill, setting.tasks);
  return engine.Run(source);
}

// `want` in one number, and next to nothing in all others.
void ExpectOnly(const RunStats& stats, double SlotSeconds::* grown,
                double want) {
  double sum = 0;
  for (double SlotSeconds::* const part :
       {&SlotSeconds::queue, &SlotSeconds::files, &SlotSeconds::control,
        &SlotSeconds::data, &SlotSeconds::backoff}) {
    const double seconds = stats.slot_seconds.*part;
    sum += seconds;
    if (part == grown) {
      EXPECT(seconds >= want);
      EXPECT(seconds < 2 * want);
    } else {
      EXPECT(seconds < want / 2);
    }
  }
  EXPECT(sum <= stats.seconds * static_cast<double>(stats.slots) + 0.001);
}

TEST(Files) {
  Setting setting;
  setting.on_fill = [](S3Conn&) { std::this_thread::sleep_for(kSleep); };
  ExpectOnly(Run(setting), &SlotSeconds::files, kTasks * kDelay);
}

TEST(ControlRequests) {
  Setting setting;
  setting.on_fill = [](S3Conn& control) {
    S3Request request;
    request.method = "HEAD";
    request.bucket = "bucket";
    request.key = "control";
    control.Run(request);
    control.Pause(kDelay / 2);  // between two attempts of such a request
  };
  setting.faults = [](const StoreRequest& request) {
    Fault fault;
    if (request.method == "HEAD") {
      fault.delay = kSleep / 2;
    }
    return fault;
  };
  ExpectOnly(Run(setting), &SlotSeconds::control, kTasks * kDelay);
}

TEST(DataRequests) {
  Setting setting;
  setting.faults = [](const StoreRequest&) {
    Fault fault;
    fault.delay = kSleep;
    return fault;
  };
  ExpectOnly(Run(setting), &SlotSeconds::data, kTasks * kDelay);
}

TEST(PausesBeforeAnotherAttempt) {
  Setting setting;
  setting.tasks = 1;
  setting.retry_delay = [](int) { return kDelay; };
  auto failures = std::make_shared<std::atomic<int>>(3);
  setting.faults = [failures](const StoreRequest&) {
    Fault fault;
    if ((*failures)-- > 0) {
      fault.reply = StoreReply{503, {}, "", {}};
    }
    return fault;
  };
  const RunStats stats = Run(setting);
  ExpectOnly(stats, &SlotSeconds::backoff, 3 * kDelay);
  EXPECT_EQ(stats.retries.requests, 1u);
  EXPECT_EQ(stats.retries.retries, 3u);
}

TEST(WaitingForAnIoThread) {
  // There are 16 I/O threads at most. So half of these slots have to wait
  // while the others read their files. That takes much longer than 32 requests
  // on a busy machine.
  static constexpr double kRead = 0.4;
  Setting setting;
  setting.slots = 32;
  setting.tasks = 32;
  setting.on_fill = [](S3Conn&) {
    std::this_thread::sleep_for(std::chrono::duration<double>(kRead));
  };
  const RunStats stats = Run(setting);
  EXPECT_EQ(stats.slots, 32u);
  EXPECT(stats.slot_seconds.queue >= 16 * kRead * 0.9);
  EXPECT(stats.slot_seconds.files >= 32 * kRead);
  EXPECT(stats.slot_seconds.data < 16 * kRead);
}

TEST(RunsDoNotAddUp) {
  FakeStore store;
  EngineConfig config;
  config.buffers.request_size = 100;
  const S3Config s3 = store.Config();
  Engine engine(s3, config, nullptr);
  Uploads slow([](S3Conn&) { std::this_thread::sleep_for(kSleep); });
  EXPECT(engine.Run(slow).slot_seconds.files >= kTasks * kDelay);
  Uploads fast([](S3Conn&) {});
  EXPECT(engine.Run(fast).slot_seconds.files < kDelay);
}

TEST(TextHasItsUnitAndDenominator) {
  RunStats stats;
  stats.slots = 16;
  stats.seconds = 2;
  stats.slot_seconds = {8, 4, 2, 12, 1};  // of 32
  const std::string text = SlotTimeText(stats);
  for (const char* line :
       {"16 request slots", "average over 2.00 s", " 4.00  waited for an I/O",
        " 2.00  read or wrote files", " 1.00  made control requests",
        " 6.00  moved data", " 0.50  waited before another attempt",
        " 2.50  had nothing to do"}) {
    if (text.find(line) == std::string::npos) {
      EXPECT_EQ(text, line);
    }
  }
  EXPECT_EQ(SlotTimeText(RunStats{}), "");
}

}  // namespace
}  // namespace verbs3
