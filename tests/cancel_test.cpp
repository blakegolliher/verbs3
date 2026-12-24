// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cancel.h"

#include <chrono>
#include <thread>

#include "engine.h"
#include "ops.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// W10.02
TEST(RetryDelaysGrowUpToALimit) {
  EXPECT_EQ(retryDelay(1), 0.1);
  EXPECT_EQ(retryDelay(2), 0.4);
  EXPECT_EQ(retryDelay(3), 1.6);
  for (int failures = 4; failures <= 20; ++failures) {
    EXPECT_EQ(retryDelay(failures), 5.0);
  }
}

double SecondsFor(const std::function<void()>& function) {
  const double start = now();
  function();
  return now() - start;
}

// Sets the flag after 100 ms.
class CancelSoon {
 public:
  explicit CancelSoon(CancelFlag& flag)
      : thread_([&flag] {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          flag = true;
        }) {}

 private:
  std::jthread thread_;
};

TEST(PausesEndWhenTheyAreCancelled) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Conn connection(config, 0);
  EXPECT(SecondsFor([&] { connection.pause(0.1); }) >= 0.1);

  CancelFlag cancel{false};
  connection.cancelOn(&cancel);
  const CancelSoon soon(cancel);
  const double seconds = SecondsFor([&] { connection.pause(60); });
  EXPECT(seconds > 0.09 && seconds < 1);
}

TEST(DeadlinesEndEverything) {
  FakeStore store;
  store.set_faults([](const StoreRequest&) {
    Fault fault;
    fault.reply = StoreReply{503, {}, "", {}};
    return fault;
  });
  const S3Config config = store.Config();
  S3Conn connection(config, 0);
  connection.cancelAt(now() + 0.3);
  bool aborted = true;
  // Without the deadline, this takes 10 rounds of 2 seconds.
  const double seconds = SecondsFor(
      [&] { aborted = abortUpload(connection, "bucket", "key", "id"); });
  EXPECT(!aborted);
  EXPECT(seconds < 1);
  EXPECT_EQ(store.Count("DELETE"), 2u);

  const size_t before = store.log().size();
  EXPECT(!abortUpload(connection, "bucket", "key", "id"));
  EXPECT_EQ(store.log().size(), before);
}

// Requests that only read end at once. The others get a few seconds, because
// their answer says what the server did.
TEST(CancelledWritesCanStillGetTheirAnswer) {
  FakeStore store;
  store.set_faults([](const StoreRequest&) {
    Fault fault;
    fault.delay = std::chrono::milliseconds(1000);
    return fault;
  });
  const S3Config config = store.Config();
  for (const char* method : {"GET", "HEAD", "PUT", "DELETE"}) {
    const bool reads = method[0] == 'G' || method[0] == 'H';
    CancelFlag cancel{false};
    S3Conn connection(config, 0);
    connection.cancelOn(&cancel);
    const CancelSoon soon(cancel);
    S3Request request;
    request.method = method;
    request.bucket = "bucket";
    request.key = "key";
    S3Response response;
    const double seconds =
        SecondsFor([&] { response = connection.run(request); });
    EXPECT_EQ(response.status == 0, reads);
    EXPECT_EQ(seconds < 0.9, reads);
  }
}

// One request that needs three retries is something else than three requests
// that need one.
class SingleObject : public Source {
 public:
  bool next(size_t, Task& task, char*) override {
    task.req.method = "PUT";
    task.req.bucket = "bucket";
    task.req.key = "key";
    task.transfer = Transfer::kUpload;
    task.len = 10;
    return !started_.exchange(true);
  }

 private:
  std::atomic<bool> started_{false};
};

TEST(RetriesAndRetriedRequestsAreCountedSeparately) {
  FakeStore store;
  auto left = std::make_shared<std::atomic<int>>(3);
  store.set_faults([left](const StoreRequest&) {
    Fault fault;
    if ((*left)-- > 0) {
      fault.reply = StoreReply{503, {}, "", {}};
    }
    return fault;
  });
  const S3Config config = store.Config();
  EngineConfig engine_config;
  engine_config.buffers.threads = engine_config.buffers.concurrency = 1;
  engine_config.buffers.requestSize = 10;
  engine_config.retryDelay = [](int) { return 0.001; };
  Engine engine(config, engine_config, nullptr);
  SingleObject source;
  const RunStats stats = engine.run(source);
  EXPECT_EQ(stats.retries.requests, 1u);
  EXPECT_EQ(stats.retries.retries, 3u);
  EXPECT_EQ(stats.retries.reasons.size(), 3u);
}

}  // namespace
}  // namespace verbs3
