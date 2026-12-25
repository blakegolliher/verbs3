// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How requests, pauses and runs end early, and how often they are repeated.
#include "cancel.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "engine.h"
#include "run_stats.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "source.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

TEST(RetryDelaysGrowUpToALimit) {
  EXPECT_EQ(RetryDelay(1), 0.1);
  EXPECT_EQ(RetryDelay(2), 0.4);
  EXPECT_EQ(RetryDelay(3), 1.6);
  for (int failures = 4; failures <= 20; ++failures) {
    EXPECT_EQ(RetryDelay(failures), 5.0);
  }
}

// Returns how long the function takes.
double SecondsFor(const std::function<void()>& function) {
  const double start = Now();
  function();
  return Now() - start;
}

// Sets the flag after 100 ms.
class CancelSoon {
 public:
  // The flag must outlive this.
  explicit CancelSoon(CancelFlag* flag)
      : thread_([flag] {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          *flag = true;
        }) {}
  CancelSoon(const CancelSoon&) = delete;
  CancelSoon& operator=(const CancelSoon&) = delete;

 private:
  std::jthread thread_;
};

TEST(PausesEndWhenTheyAreCancelled) {
  const FakeStore store;
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  EXPECT_GE(SecondsFor([&] { connection.Pause(0.1); }), 0.1);

  CancelFlag cancel{false};
  connection.CancelOn(&cancel);
  const double seconds = SecondsFor([&] {
    const CancelSoon soon(&cancel);
    connection.Pause(60);
  });
  EXPECT_GE(seconds, 0.1);
  EXPECT_LT(seconds, 1);
}

TEST(DeadlinesEndEverything) {
  FakeStore store;
  store.set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.reply = EmptyReply(503);
    return fault;
  });
  const S3Config config = store.Config();
  S3Connection connection(&config, 0);
  connection.CancelAt(Now() + 0.3);
  // Without the deadline, this takes 10 rounds of more than 4 seconds.
  const double seconds = SecondsFor([&] {
    EXPECT_ERROR(AbortUpload(connection, "bucket", "key", "id"), "HTTP 503");
  });
  EXPECT_LT(seconds, 1);
  EXPECT_EQ(store.Count("DELETE"), 2U);

  const size_t before = store.log().size();
  EXPECT_ERROR(AbortUpload(connection, "bucket", "key", "id"), "no time left");
  EXPECT_EQ(store.log().size(), before);
}

// Requests that only read end soon. The others get a few seconds, because their
// answer says what the server did.
TEST(CancelledWritesCanStillGetTheirAnswer) {
  FakeStore store;
  store.set_faults([](const StoreRequest& /*request*/) {
    Fault fault;
    fault.delay = std::chrono::milliseconds(2000);
    return fault;
  });
  const S3Config config = store.Config();
  // A request that is cancelled soon, and what became of it.
  struct Attempt {
    const char* method;
    bool only_reads;
    bool is_answered = false;
    double seconds = 0;
  };
  Attempt attempts[] = {
      {"GET", true}, {"HEAD", true}, {"PUT", false}, {"DELETE", false}};
  {
    std::vector<std::jthread> threads;
    for (Attempt& attempt : attempts) {
      threads.emplace_back([&config, &attempt] {
        CancelFlag cancel{false};
        S3Connection connection(&config, 0);
        connection.CancelOn(&cancel);
        const CancelSoon soon(&cancel);
        S3Request request;
        request.method = attempt.method;
        request.bucket = "bucket";
        request.key = "key";
        attempt.seconds = SecondsFor(
            [&] { attempt.is_answered = connection.Run(request).status != 0; });
      });
    }
  }
  for (const Attempt& attempt : attempts) {
    EXPECT_EQ(attempt.is_answered, !attempt.only_reads);
    // Recent versions of libcurl look at the flag only once a second.
    EXPECT_EQ(attempt.seconds < 1.8, attempt.only_reads);
  }
}

// Uploads one object.
class SingleObject : public Source {
 public:
  bool Next(Task& task, char* /*buffer*/) override {
    task.request.method = "PUT";
    task.request.bucket = "bucket";
    task.request.key = "key";
    task.direction = Direction::kUpload;
    task.size = 10;
    return !started_.exchange(true);
  }

 private:
  std::atomic<bool> started_{false};
};

// One request that needs three retries is something else than three requests
// that need one.
TEST(RetriesAndRetriedRequestsAreCountedSeparately) {
  FakeStore store;
  auto left = std::make_shared<std::atomic<int>>(3);
  store.set_faults([left](const StoreRequest& /*request*/) {
    Fault fault;
    if ((*left)-- > 0) {
      fault.reply = EmptyReply(503);
    }
    return fault;
  });
  const S3Config config = store.Config();
  EngineConfig engine_config;
  engine_config.buffer_plan.request_size = 10;
  engine_config.retry_delay = [](int /*failures*/) { return 0.001; };
  Engine engine(&config, engine_config, nullptr);
  SingleObject source;
  const RunStats stats = engine.Run(source);
  EXPECT_EQ(stats.retries.requests, 1U);
  EXPECT_EQ(stats.retries.retries, 3U);
  EXPECT_EQ(stats.retries.reasons.size(), 3U);
}

TEST(ClosedTerminalInterruptsOnlyWithoutNohup) {
  signal(SIGHUP, SIG_IGN);  // As nohup does it.
  InstallSignalHandlers();
  raise(SIGHUP);
  EXPECT(!interrupted);

  signal(SIGHUP, SIG_DFL);
  InstallSignalHandlers();
  raise(SIGHUP);
  EXPECT(interrupted);
  raise(SIGHUP);  // This one must not end the program.
}

}  // namespace
}  // namespace verbs3
