// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the engine does when the system or libcurl fails: it must end soon, name
// the cause, release everything, and never touch the source again.
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>

#include "engine.h"
#include "options.h"
#include "protocol.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "source.h"
#include "support/failures.h"
#include "support/fake_home.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "sync.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr int kThreads = 2;
constexpr int kConcurrency = 3;
constexpr size_t kObjects = 12;
constexpr size_t kSize = 100000;
// In seconds. No failure may delay the end of a run longer than this.
constexpr double kSoon = 8;

// Returns the contents of the object with this number. No two are the same.
std::string DataOf(size_t object) {
  return std::string(kSize - object, static_cast<char>('a' + object));
}

// Fills buffers and takes their content on the I/O threads, like cp does.
class JobSource : public Source {
 public:
  // Fails at the object with this number, if there is one.
  JobSource(Direction direction, size_t failing_object)
      : failing_object_(failing_object), direction_(direction) {}
  JobSource(const JobSource&) = delete;
  JobSource& operator=(const JobSource&) = delete;
  // An engine that still uses this afterwards then gets tasks that it refuses.
  ~JobSource() override { direction_ = Direction::kNone; }

  bool Next(Task& task, char* /*buffer*/) override {
    const size_t object = next_++;
    if (object >= kObjects) {
      return false;
    }
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = std::to_string(object);
    task.direction = direction_;
    task.item = object;
    task.size = DataOf(object).size();
    return true;
  }
  bool NeedsFill(const Task& /*task*/) const override {
    return direction_ == Direction::kUpload;
  }
  void Fill(Task& task, char* buffer, S3Connection& /*control*/) override {
    if (task.item == failing_object_) {
      throw Error("injected fill failure");
    }
    std::memcpy(buffer, DataOf(task.item).data(), task.size);
  }
  FinishAction Finish(Task& /*task*/, const S3Response& /*response*/,
                      char* /*buffer*/) override {
    if (direction_ == Direction::kDownload) {
      return FinishAction::kDrain;
    }
    ++done_;
    return FinishAction::kComplete;
  }
  void Drain(Task& task, char* buffer, S3Connection& /*control*/) override {
    if (task.item == failing_object_) {
      throw 42;  // Not even an exception.
    }
    wrong_ += std::string(buffer, task.size) == DataOf(task.item) ? 0 : 1;
    ++done_;
  }

  // Returns true if all objects were moved, and with the right data.
  bool AllRight() const { return done_ == kObjects && wrong_ == 0; }

 private:
  const size_t failing_object_;
  std::atomic<Direction> direction_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> done_{0};
  std::atomic<size_t> wrong_{0};
};

// An engine with a store that has all objects. The threads of the store aren't
// subject to the failures. The NIC is, because the engine's threads register
// the buffers.
class Fixture {
 public:
  explicit Fixture(Transport transport)
      : transport_(transport), store_(&nic_, ExemptThread) {
    engine_config_.buffer_plan.threads = kThreads;
    engine_config_.buffer_plan.concurrency = kConcurrency;
    engine_config_.buffer_plan.request_size = kSize;
    engine_config_.retry_delay = [](int /*failures*/) { return 0.001; };
  }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  FakeNic& nic() { return nic_; }
  const FakeNic& nic() const { return nic_; }
  FakeStore& store() { return store_; }

  void MakeEngine() {
    engine_ = std::make_unique<Engine>(
        &config_, engine_config_,
        transport_ == Transport::kRdma ? &nic_ : nullptr);
  }
  void DestroyEngine() { engine_.reset(); }

  // Runs one complete job. Its source is gone before anything else happens.
  void Run(Direction direction, size_t failing_object = SIZE_MAX) {
    const auto source = std::make_unique<JobSource>(direction, failing_object);
    engine_->Run(*source);
    if (!source->AllRight()) {
      throw Error("the engine reported a success that is none");
    }
  }

  // Makes an engine, and runs one job in each direction.
  void RunAll() {
    MakeEngine();
    Run(Direction::kUpload);
    Run(Direction::kDownload);
  }

 private:
  const Transport transport_;
  FakeNic nic_;
  FakeStore store_;
  const S3Config config_ = store_.Config();
  EngineConfig engine_config_;
  std::unique_ptr<Engine> engine_;
};

// Checks that the engine, which is gone, released everything. `after` says what
// happened to it.
void ExpectNothingLeft(const Fixture& fixture, const std::string& after) {
  const Resources left = LiveResources();
  const size_t registrations = fixture.nic().live_registrations();
  EXPECT_OR_SAY(
      left.mapped_bytes == 0 && left.multi_handles == 0 &&
          left.easy_handles == 0 && registrations == 0,
      StrFormat("%" PRId64 " bytes, %d multi and %d easy handles, %zu "
                "registrations are left after ",
                left.mapped_bytes, left.multi_handles, left.easy_handles,
                registrations) +
          after);
}

// Returns how often a run without failures calls the function.
int CountCalls(FailingFunction call, Transport transport) {
  Fixture fixture(transport);
  FailNth(call, 0);
  fixture.RunAll();
  StopFailing();
  return CallCount();
}

// Runs everything with the failures that `start_failing` sets up. Returns the
// error, or an empty string if there was none. `what` is for messages.
std::string RunWithFailures(Transport transport, const std::string& what,
                            const std::function<void()>& start_failing) {
  Fixture fixture(transport);
  const double start = Now();
  std::string error;
  start_failing();
  try {
    fixture.RunAll();
  } catch (const std::bad_alloc&) {
    StopFailing();  // First, because the text needs memory, too.
    error = "not enough memory";
  } catch (const std::exception& e) {
    StopFailing();
    error = e.what();
  }
  StopFailing();
  EXPECT_OR_SAY(Now() - start < kSoon, what + " took too long");
  fixture.DestroyEngine();
  ExpectNothingLeft(fixture, what);
  return error;
}

// Lets many of the calls fail, each in a fresh engine, once alone and once with
// all later ones. The error then has to contain `reason`. Returns how many runs
// failed: the engine can live with some failures.
int FailEveryCall(FailingFunction call, const std::string& reason,
                  Transport transport = Transport::kRdma) {
  constexpr int kRuns = 60;
  const int calls = CountCalls(call, transport);
  EXPECT(calls > 0);
  int failed_runs = 0;
  const auto check = [&](const std::string& what, const std::string& error) {
    if (error.empty()) {
      return;
    }
    ++failed_runs;
    EXPECT_OR_SAY(
        error.find(reason) != std::string::npos,
        "'" + reason + "' isn't the reason of " + what + ": " + error);
  };
  for (int n = 1; n <= calls; n += std::max(1, calls / kRuns)) {
    const std::string once = StrFormat("%s %d of %d", NameOf(call), n, calls);
    check(once, RunWithFailures(transport, once, [&] { FailNth(call, n); }));
    const std::string always = once + " and all later ones";
    check(always,
          RunWithFailures(transport, always, [&] { FailFrom(call, n); }));
  }
  return failed_runs;
}

TEST(ControlWithoutFailures) {
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    Fixture fixture(transport);
    fixture.RunAll();
    EXPECT_EQ(fixture.store().objects().size(), kObjects);
    EXPECT_EQ(LiveResources().multi_handles, 2);
    EXPECT(LiveResources().mapped_bytes > 0);
    fixture.DestroyEngine();
    ExpectNothingLeft(fixture, "a normal run");
  }
  EXPECT_EQ(LiveResources().reserved_bytes, 0);
}

TEST(EveryMappingCanFail) {
  EXPECT(FailEveryCall(FailingFunction::kMap, "buffer") > 0);
}
TEST(EveryThreadCanFailToStart) {
  EXPECT(FailEveryCall(FailingFunction::kStartThread, "thread") > 0);
}
TEST(EveryConnectionCanFail) {
  EXPECT(FailEveryCall(FailingFunction::kEasyInit, "libcurl") > 0);
}
TEST(EveryAllocationCanFail) {
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    EXPECT(FailEveryCall(FailingFunction::kAllocate, "not enough memory",
                         transport) > 0);
  }
}

TEST(EveryRegistrationCanFail) {
  for (int n = 0; n < kThreads * kConcurrency; ++n) {
    Fixture fixture(Transport::kRdma);
    fixture.nic().set_registrations_until_failure(n);
    EXPECT_ERROR(fixture.MakeEngine(), "injected registration failure");
    ExpectNothingLeft(fixture, "a failed registration");
  }
}

TEST(FillAndDrainCanFail) {
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    Fixture fixture(transport);
    fixture.RunAll();
    EXPECT_ERROR(fixture.Run(Direction::kUpload, /*failing_object=*/5),
                 "injected fill failure");
    EXPECT_ERROR(fixture.Run(Direction::kDownload, /*failing_object=*/5),
                 "unknown");
    // The engine is as good as new.
    fixture.Run(Direction::kUpload);
    fixture.Run(Direction::kDownload);
    fixture.DestroyEngine();
    ExpectNothingLeft(fixture, "failed disk operations");
  }
}

TEST(EveryCallOfLibcurlCanFail) {
  for (const FailingFunction call :
       {FailingFunction::kMultiInit, FailingFunction::kSetOption,
        FailingFunction::kAppendHeader, FailingFunction::kAdd,
        FailingFunction::kRemove, FailingFunction::kPerform,
        FailingFunction::kPoll}) {
    EXPECT(FailEveryCall(call, "libcurl") > 0);
  }
}

// The worker looks for results by itself now and then.
TEST(LostWakeupsDelayButLoseNothing) {
  EXPECT_EQ(FailEveryCall(FailingFunction::kWakeup, "no error"), 0);
}

// Fails the first transfer of every object, but the engine can't know how far
// it got.
void InjectTransferFailures(FakeStore& store) {
  struct Seen {
    std::mutex mutex;
    // Guarded by the mutex.
    std::set<std::string> requests;
  };
  auto seen = std::make_shared<Seen>();
  store.set_faults([seen](const StoreRequest& request) {
    Fault fault;
    if (!request.headers.contains("x-amz-rdma-token")) {
      return fault;
    }
    const std::lock_guard lock(seen->mutex);
    if (seen->requests.insert(request.method + request.key).second) {
      fault.apply = request.method == "GET";
      fault.rdma_bytes = 1000;
      if (request.method == "PUT") {
        fault.reply = EmptyReply(503);
      }
    }
    return fault;
  });
}

// After a failed transfer the server could still use the buffer.
TEST(RetiredAddressesStayReserved) {
  const int64_t before = LiveResources().reserved_bytes;
  Fixture fixture(Transport::kRdma);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  fixture.Run(Direction::kUpload);
  fixture.Run(Direction::kDownload);
  fixture.DestroyEngine();
  EXPECT(LiveResources().reserved_bytes > before);
  ExpectNothingLeft(fixture, "retries");
}

TEST(FailedRevocationEndsTheRun) {
  Fixture fixture(Transport::kRdma);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  fixture.nic().set_revocations_until_failure(0);
  const std::string error =
      testing::ErrorOf([&fixture] { fixture.Run(Direction::kUpload); });
  EXPECT_CONTAINS(error, "injected revocation failure");
  EXPECT_CONTAINS(error, "HTTP 503");  // Why it was needed.
  fixture.store().set_faults(nullptr);
  fixture.Run(Direction::kUpload);  // With other buffers.
  fixture.DestroyEngine();
  // That registration is still alive, so its memory must be too.
  EXPECT_EQ(fixture.nic().live_registrations(), 1U);
  EXPECT(LiveResources().mapped_bytes > 0);
}

TEST(FailedReservationEndsTheRun) {
  const int64_t before = LiveResources().mapped_bytes;
  Fixture fixture(Transport::kRdma);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  FailNth(FailingFunction::kReserve, 1);
  EXPECT_ERROR(fixture.Run(Direction::kUpload), "reserve");
  StopFailing();
  fixture.DestroyEngine();
  EXPECT_EQ(fixture.nic().live_registrations(), 0U);
  // Its addresses are still in use, so nothing else can get them.
  EXPECT(LiveResources().mapped_bytes > before);
}

// If one unfinished upload can't be aborted, the others still have to go.
TEST(OneFailureDoesNotKeepOtherUploadsFromBeingAborted) {
  constexpr size_t kPart = 4096;
  const FakeHome home;
  home.SetKeys();
  std::atomic<bool> has_a = false;
  std::atomic<bool> has_b = false;
  std::atomic<bool> is_aborting = false;
  FakeStore store(/*nic=*/nullptr, ExemptThread);
  store.set_faults([&](const StoreRequest& request) {
    Fault fault;
    if (request.method == "PUT") {
      (request.key == "a" ? has_a : has_b) = true;
      if (request.query.at("partNumber") == "2") {
        // By then, both files have a multipart upload.
        while (!has_a || !has_b) {
          std::this_thread::yield();
        }
        fault.apply = false;
        fault.reply = EmptyReply(403);
      }
    } else if (request.method == "DELETE" && !is_aborting.exchange(true)) {
      // The next request of the client is to look what is left of this upload.
      FailNth(FailingFunction::kAppendHeader, 1);
    }
    return fault;
  });
  home.directory().Write("files/a", std::string(2 * kPart, 'a'));
  home.directory().Write("files/b", std::string(2 * kPart, 'b'));

  Options options;
  options.arguments = {home.directory().PathOf("files"), "s3://bucket"};
  options.endpoints = "http://127.0.0.1:" + std::to_string(store.port());
  options.transport = Transport::kTcp;
  options.threads = 1;
  options.concurrency = 4;
  options.part_size = kPart;
  EXPECT_ERROR(RunSync(options), "HTTP 403");
  EXPECT(CallCount() > 0);
  StopFailing();
  EXPECT_EQ(store.open_uploads(), 0U);
}

}  // namespace
}  // namespace verbs3
