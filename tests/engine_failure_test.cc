// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the engine does when the system or libcurl fails: it must end soon, name
// the cause, release everything, and never touch the source again.  W08, W09
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <set>

#include "engine.h"
#include "support/failures.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kObjects = 12;
constexpr size_t kSize = 100000;
constexpr double kSoon = 8;  // seconds

std::string DataOf(size_t object) {
  return std::string(kSize - object, static_cast<char>('a' + object));
}

// Fills buffers and takes their content on the I/O threads, like cp does.
class JobSource : public Source {
 public:
  explicit JobSource(Transfer transfer) : transfer_(transfer) {}
  ~JobSource() override { transfer_ = Transfer::kNone; }

  bool Next(Task& task, char*) override {
    const size_t object = next_++;
    if (object >= kObjects) {
      return false;
    }
    task.req.method = transfer_ == Transfer::kUpload ? "PUT" : "GET";
    task.req.bucket = "bucket";
    task.req.key = std::to_string(object);
    task.transfer = transfer_;
    task.item = object;
    task.len = DataOf(object).size();
    return true;
  }
  bool NeedsFill(const Task&) override {
    return transfer_ == Transfer::kUpload;
  }
  void Fill(Task& task, char* buffer, S3Conn&) override {
    if (task.item == fail_at) {
      throw Error("injected fill failure");
    }
    std::memcpy(buffer, DataOf(task.item).data(), task.len);
  }
  FinishAction Finish(Task&, const S3Response&, char*) override {
    if (transfer_ == Transfer::kDownload) {
      return FinishAction::kDrain;
    }
    ++done_;
    return FinishAction::kComplete;
  }
  void Drain(Task& task, char* buffer, S3Conn&) override {
    if (task.item == fail_at) {
      throw 42;  // not even an exception
    }
    wrong_ += std::string(buffer, task.len) == DataOf(task.item) ? 0 : 1;
    ++done_;
  }

  bool AllRight() const { return done_ == kObjects && wrong_ == 0; }
  size_t done() const { return done_; }
  size_t fail_at = SIZE_MAX;

 private:
  std::atomic<Transfer> transfer_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> done_{0};
  std::atomic<size_t> wrong_{0};
};

class Fixture {
 public:
  explicit Fixture(bool rdma) : rdma_(rdma) {
    FakeStore::on_thread_start = ExemptThread;
    store_ = std::make_unique<FakeStore>(&nic);
    config_ = store_->Config();
    engine_config_.buffers.threads = 2;
    engine_config_.buffers.concurrency = 3;
    engine_config_.buffers.request_size = kSize;
    engine_config_.retry_delay = [](int) { return 0.001; };
  }

  void MakeEngine() {
    engine_ = std::make_unique<Engine>(config_, engine_config_,
                                       rdma_ ? &nic : nullptr);
  }
  void DestroyEngine() { engine_.reset(); }

  // One complete job. The source is gone before anything else happens.
  void Run(Transfer transfer, size_t fail_at = SIZE_MAX) {
    auto source = std::make_unique<JobSource>(transfer);
    source->fail_at = fail_at;
    engine_->Run(*source);
    if (!source->AllRight()) {
      throw Error("the engine reported a success that is none");
    }
  }

  void RunAll() {
    MakeEngine();
    Run(Transfer::kUpload);
    Run(Transfer::kDownload);
  }

  FakeNic nic;
  FakeStore& store() { return *store_; }
  Engine& engine() { return *engine_; }

 private:
  const bool rdma_;
  std::unique_ptr<FakeStore> store_;
  S3Config config_;
  EngineConfig engine_config_;
  std::unique_ptr<Engine> engine_;
};

void ExpectNothingLeft(const Fixture& fixture, const std::string& after) {
  const Resources left = LiveResources();
  const bool clean = left.mapped_bytes == 0 && left.multi_handles == 0 &&
                     left.easy_handles == 0 &&
                     fixture.nic.live_registrations() == 0;
  if (!clean) {
    EXPECT_EQ(
        StrFormat("%lld bytes, %d multi and %d easy handles, %zu "
                  "registrations are left after ",
                  static_cast<long long>(left.mapped_bytes), left.multi_handles,
                  left.easy_handles, fixture.nic.live_registrations()) +
            after,
        "nothing");
  }
  EXPECT(clean);
}

// Lets every call fail once, each in a fresh engine, and sometimes also all
// later ones. The job then has to fail with `reason`, unless it is a failure
// that the engine can live with.
void FailEveryCall(Call call, const std::string& reason, bool rdma,
                   bool harmless = false) {
  int total = 0;
  {
    Fixture fixture(rdma);
    FailNth(call, 0);
    fixture.RunAll();
    total = CallsSinceFailNth();
    StopFailing();
  }
  EXPECT(total > 0);
  const int step = std::max(1, total / 60);
  int failures = 0;
  for (int n = 1; n <= total; n += step) {
    for (const bool all_later_ones : {false, true}) {
      const std::string what =
          StrFormat("%s %d of %d%s", NameOf(call), n, total,
                    all_later_ones ? " and all later ones" : "");
      Fixture fixture(rdma);
      const double start = Now();
      std::string message;
      FailNth(call, n, all_later_ones);
      try {
        fixture.RunAll();
      } catch (const std::bad_alloc&) {
        StopFailing();
        message = "not enough memory";
      } catch (const std::exception& e) {
        StopFailing();
        message = e.what();
      }
      StopFailing();
      if (Now() - start > kSoon) {
        EXPECT_EQ(what + " took too long", "");
      }
      if (!message.empty()) {
        ++failures;
        if (message.find(reason) == std::string::npos) {
          EXPECT_EQ(what + ": " + message, reason);
        }
      }
      fixture.DestroyEngine();
      ExpectNothingLeft(fixture, what);
    }
  }
  EXPECT_EQ(failures > 0, !harmless);
}

TEST(ControlWithoutFailures) {
  for (const bool rdma : {true, false}) {
    Fixture fixture(rdma);
    fixture.RunAll();
    EXPECT_EQ(fixture.store().objects().size(), kObjects);
    EXPECT_EQ(LiveResources().multi_handles, 2);
    EXPECT(LiveResources().mapped_bytes > 0);
    fixture.DestroyEngine();
    ExpectNothingLeft(fixture, "a normal run");
  }
  EXPECT_EQ(LiveResources().reserved_bytes, 0);
}

// W08.01
TEST(EveryMappingCanFail) { FailEveryCall(Call::kMap, "buffer", true); }
TEST(EveryThreadCanFailToStart) {
  FailEveryCall(Call::kStartThread, "thread", true);
}
TEST(EveryConnectionCanFail) {
  FailEveryCall(Call::kEasyInit, "libcurl", true);
}
TEST(EveryAllocationCanFail) {
  FailEveryCall(Call::kAllocate, "not enough memory", true);
  FailEveryCall(Call::kAllocate, "not enough memory", false);
}

TEST(EveryRegistrationCanFail) {
  for (int n = 0; n < 6; ++n) {
    Fixture fixture(true);
    fixture.nic.registrations_until_failure = n;
    EXPECT_ERROR(fixture.MakeEngine(), "injected registration failure");
    ExpectNothingLeft(fixture, "a failed registration");
  }
}

TEST(FillAndDrainCanFail) {
  for (const bool rdma : {true, false}) {
    Fixture fixture(rdma);
    fixture.RunAll();
    EXPECT_ERROR(fixture.Run(Transfer::kUpload, 5), "injected fill failure");
    EXPECT_ERROR(fixture.Run(Transfer::kDownload, 5), "unknown");
    // The engine is as good as new.
    fixture.Run(Transfer::kUpload);
    fixture.Run(Transfer::kDownload);
    fixture.DestroyEngine();
    ExpectNothingLeft(fixture, "failed disk operations");
  }
}

// W09.01
TEST(EveryCallOfLibcurlCanFail) {
  FailEveryCall(Call::kMultiInit, "libcurl", true);
  FailEveryCall(Call::kSetOption, "libcurl", true);
  FailEveryCall(Call::kAppendHeader, "libcurl", true);
  FailEveryCall(Call::kAdd, "libcurl", true);
  FailEveryCall(Call::kRemove, "libcurl", true);
  FailEveryCall(Call::kPerform, "libcurl", true);
  FailEveryCall(Call::kPoll, "libcurl", true);
}

// The worker looks for results by itself now and then.
TEST(LostWakeupsDelayButLoseNothing) {
  FailEveryCall(Call::kWakeup, "", true, /*harmless=*/true);
}

// Fails the first transfer of every object, but the engine can't know how far
// it got.
void InjectTransferFailures(FakeStore& store) {
  struct Seen {
    std::mutex mutex;
    std::set<std::string> requests;  // guarded by mutex
  };
  auto seen = std::make_shared<Seen>();
  store.set_faults([seen](const StoreRequest& request) {
    Fault fault;
    if (request.headers.count("x-amz-rdma-token") == 0) {
      return fault;
    }
    const std::lock_guard lock(seen->mutex);
    if (seen->requests.insert(request.method + request.key).second) {
      fault.apply = request.method == "GET";
      fault.rdma_bytes = 1000;
      if (request.method == "PUT") {
        fault.reply = StoreReply{503, {}, "", {}};
      }
    }
    return fault;
  });
}

// W08.02: after a failed transfer the server could still use the buffer.
TEST(RetiredAddressesStayReserved) {
  const int64_t before = LiveResources().reserved_bytes;
  Fixture fixture(true);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  fixture.Run(Transfer::kUpload);
  fixture.Run(Transfer::kDownload);
  fixture.DestroyEngine();
  EXPECT(LiveResources().reserved_bytes > before);
  ExpectNothingLeft(fixture, "retries");
}

TEST(FailedRevocationEndsTheRun) {
  Fixture fixture(true);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  fixture.nic.revocations_until_failure = 0;
  const std::string error =
      testing::ErrorOf([&fixture] { fixture.Run(Transfer::kUpload); });
  EXPECT(error.find("injected revocation failure") != std::string::npos);
  EXPECT(error.find("HTTP 503") != std::string::npos);  // why it was needed
  fixture.store().set_faults(nullptr);
  fixture.Run(Transfer::kUpload);  // with other buffers
  fixture.DestroyEngine();
  // That registration is still alive, so its memory must be too.
  EXPECT_EQ(fixture.nic.live_registrations(), 1u);
  EXPECT(LiveResources().mapped_bytes > 0);
}

TEST(FailedReservationEndsTheRun) {
  const int64_t before = LiveResources().mapped_bytes;
  Fixture fixture(true);
  InjectTransferFailures(fixture.store());
  fixture.MakeEngine();
  FailNth(Call::kReserve, 1);
  EXPECT_ERROR(fixture.Run(Transfer::kUpload), "reserve");
  StopFailing();
  fixture.DestroyEngine();
  EXPECT_EQ(fixture.nic.live_registrations(), 0u);
  // Its addresses are still in use, so nothing else can get them.
  EXPECT(LiveResources().mapped_bytes > before);
}

}  // namespace
}  // namespace verbs3
