// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The engine against a fake store and a fake NIC.
#include "engine.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "bench_source.h"
#include "protocol.h"
#include "s3_config.h"
#include "s3_message.h"
#include "source.h"
#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

// By key, their contents.
using Objects = std::map<std::string, std::string>;

// Uploads or downloads the given objects, one request for each.
class ListSource : public Source {
 public:
  // The objects must outlive this.
  ListSource(Direction direction, const Objects* objects)
      : direction_(direction), objects_(*objects) {
    for (const auto& [key, data] : objects_) {
      keys_.push_back(key);
    }
  }

  bool Next(Task& task, char* buffer) override {
    const size_t index = next_++;
    if (index >= keys_.size()) {
      return false;
    }
    const std::string& key = keys_[index];
    const std::string& data = objects_.at(key);
    task.request.method = direction_ == Direction::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = key;
    task.direction = direction_;
    task.size = data.size();
    if (direction_ == Direction::kUpload) {
      std::copy(data.begin(), data.end(), buffer);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    if (direction_ == Direction::kDownload) {
      EXPECT(std::string(buffer, task.size) == objects_.at(task.request.key));
    }
    ++finished_;
    return FinishAction::kComplete;
  }

  size_t finished() const { return finished_; }

 private:
  const Direction direction_;
  const Objects& objects_;
  std::vector<std::string> keys_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> finished_{0};
};

// Returns a configuration for two requests of up to 1 MiB at the same time.
EngineConfig MakeSmallConfig() {
  EngineConfig config;
  config.buffer_plan.threads = 1;
  config.buffer_plan.concurrency = 2;
  config.buffer_plan.request_size = kMib;
  return config;
}

// There is no payload that RDMA could move, and a token for 0 bytes would
// be meaningless.
TEST(EmptyObjectsNeedNoToken) {
  FakeNic nic;
  const FakeStore store(&nic);
  const Objects objects = {{"empty", ""}, {"full", "some data here"}};
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), &nic);
  for (const Direction direction : {Direction::kUpload, Direction::kDownload}) {
    ListSource source(direction, &objects);
    engine.Run(source);
    EXPECT_EQ(source.finished(), 2U);
  }
  EXPECT(store.objects() == objects);
  EXPECT_EQ(store.log().size(), 4U);
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(request.headers.count("x-amz-rdma-token"),
              request.key == "full" ? 1U : 0U);
  }
}

// Such a server stores the empty body and answers 200 with an ETag.
TEST(ServerThatIgnoresTheTokenIsNoticed) {
  FakeNic nic;
  FakeStore store;  // Knows nothing of the NIC.
  const Objects objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), &nic);

  ListSource upload(Direction::kUpload, &objects);
  EXPECT_ERROR(engine.Run(upload), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("PUT"), 1U);
  EXPECT_EQ(store.log().front().headers.count("x-amz-rdma-token"), 1U);
  EXPECT_EQ(store.objects().at("object"), "");

  store.Put("object", "some data");
  ListSource download(Direction::kDownload, &objects);
  EXPECT_ERROR(engine.Run(download), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("GET"), 1U);
  EXPECT_EQ(upload.finished() + download.finished(), 0U);
}

// Makes the connection of the first request for object 2 close without an
// answer. The server uses its token while it serves object 3.
class LateServer {
 public:
  // The NIC must outlive this.
  LateServer(Direction direction, FakeNic* nic)
      : direction_(direction), nic_(*nic) {}
  LateServer(const LateServer&) = delete;
  LateServer& operator=(const LateServer&) = delete;

  Fault Serve(const StoreRequest& request) {
    const std::lock_guard lock(mutex_);
    const TokenInfo token =
        ParseToken(request.Header("x-amz-rdma-token")).value();
    Fault fault;
    if (request.key == "2" && !lost_) {
      lost_ = token;
      fault.apply = false;
      fault.answer = false;
    } else if (request.key == "3" && lost_) {
      late_bytes_ = direction_ == Direction::kUpload
                        ? nic_.Read(*lost_).size()
                        : nic_.Write(*lost_, "late");
    }
    return fault;
  }

  // Returns how many bytes it still moved with the old token. Throws an
  // exception if it never tried.
  size_t late_bytes() const {
    const std::lock_guard lock(mutex_);
    return late_bytes_.value();
  }

 private:
  const Direction direction_;
  FakeNic& nic_;
  // Guards everything below.
  mutable std::mutex mutex_;
  std::optional<TokenInfo> lost_;
  std::optional<size_t> late_bytes_;
};

// A server can still be at work on a request whose connection has closed. That
// must not reach the buffer of another object.
TEST(LateRdmaReachesNoOtherObject) {
  const Objects objects = {
      {"1", "the first"}, {"2", "the second"}, {"3", "the third"}};
  EngineConfig one_slot = MakeSmallConfig();
  one_slot.buffer_plan.concurrency = 1;
  one_slot.retry_delay = [](int /*failures*/) { return 0.001; };
  for (const Direction direction : {Direction::kUpload, Direction::kDownload}) {
    FakeNic nic;
    LateServer server(direction, &nic);
    FakeStore store(&nic);
    for (const auto& [key, data] : objects) {
      store.Put(key, direction == Direction::kUpload ? "older" : data);
    }
    store.set_faults([&server](const StoreRequest& request) {
      return server.Serve(request);
    });
    const S3Config config = store.Config();
    Engine engine(&config, one_slot, &nic);
    ListSource source(direction, &objects);
    EXPECT_EQ(engine.Run(source).retries.requests, 1U);
    EXPECT_EQ(source.finished(), 3U);
    EXPECT_EQ(server.late_bytes(), 0U);
    EXPECT(store.objects() == objects);
  }
}

TEST(DownloadOfAnEmptyObjectRefusesData) {
  FakeStore store;
  store.Put("object", "data");
  const Objects expected = {{"object", ""}};
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), nullptr);
  ListSource source(Direction::kDownload, &expected);
  EXPECT_ERROR(engine.Run(source), "more than the expected 0 bytes");
  EXPECT_EQ(source.finished(), 0U);
}

// An engine without registered buffers can't start to use RDMA. It must
// say so, because going on over TCP would look like a success of RDMA.
TEST(RdmaNeedsRegisteredBuffers) {
  const FakeStore store;
  const Objects objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), nullptr);
  EXPECT_ERROR(engine.SetTransport(Transport::kRdma), "no RDMA");
  EXPECT(store.log().empty());

  engine.SetTransport(Transport::kTcp);
  ListSource source(Direction::kUpload, &objects);
  engine.Run(source);
  EXPECT_EQ(source.finished(), 1U);
  EXPECT(store.objects() == objects);
}

TEST(TransportCanChangeBetweenRuns) {
  FakeNic nic;
  const FakeStore store(&nic);
  const Objects objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), &nic);  // Starts with RDMA.
  ListSource first(Direction::kUpload, &objects);
  engine.Run(first);
  engine.SetTransport(Transport::kTcp);
  ListSource second(Direction::kUpload, &objects);
  engine.Run(second);
  engine.SetTransport(Transport::kRdma);
  ListSource third(Direction::kDownload, &objects);
  engine.Run(third);

  const std::vector<StoreRequest> log = store.log();
  EXPECT_EQ(log.size(), 3U);
  EXPECT_EQ(log.at(0).headers.count("x-amz-rdma-token"), 1U);
  EXPECT_EQ(log.at(1).headers.count("x-amz-rdma-token"), 0U);
  EXPECT_EQ(log.at(2).headers.count("x-amz-rdma-token"), 1U);
}

// A clock that goes on by a millisecond whenever somebody looks at it. So the
// speed of the machine doesn't decide how much fits into a phase.
double CountingNow() {
  static std::atomic<int> calls{0};
  return ++calls * 0.001;
}

// "bench --compare" starts with RDMA. It must not matter which one is first.
TEST(BenchmarksCanMeasureTheTransportsInAnyOrder) {
  for (const Transport first : {Transport::kRdma, Transport::kTcp}) {
    FakeNic nic;
    const FakeStore store(&nic);
    const S3Config config = store.Config();
    Engine engine(&config, MakeSmallConfig(), &nic);
    BenchSource::Setup setup;
    setup.capacity = 4;
    setup.object_size = 4096;
    setup.slot_count = engine.slots();
    setup.clock = CountingNow;
    BenchSource source({.bucket = "bucket", .key = "prefix/"}, setup);
    const Transport second =
        first == Transport::kRdma ? Transport::kTcp : Transport::kRdma;
    size_t logged = 0;
    for (const Transport transport : {first, second}) {
      for (const Direction direction :
           {Direction::kUpload, Direction::kDownload}) {
        engine.SetTransport(transport);
        source.StartPhase(direction, /*warmup_seconds=*/0,
                          /*measured_seconds=*/0.2);
        engine.Run(source);
        const PhaseCounts counts = source.Counts();
        EXPECT(counts.requests > 0);
        EXPECT_EQ(counts.bytes, counts.requests * setup.object_size);

        const std::vector<StoreRequest> log = store.log();
        EXPECT(log.size() >= logged + counts.requests);
        for (; logged < log.size(); ++logged) {
          EXPECT_EQ(log[logged].method,
                    direction == Direction::kUpload ? "PUT" : "GET");
          EXPECT_EQ(log[logged].headers.count("x-amz-rdma-token"),
                    transport == Transport::kRdma ? 1U : 0U);
        }
      }
    }
  }
}

// Hands out one task that no slot can do.
class ImpossibleSource : public Source {
 public:
  ImpossibleSource(Direction direction, size_t size)
      : direction_(direction), size_(size) {}

  bool Next(Task& task, char* /*buffer*/) override {
    task.request.method = "GET";
    task.request.bucket = "bucket";
    task.request.key = "object";
    task.direction = direction_;
    task.size = size_;
    return true;
  }

 private:
  const Direction direction_;
  const size_t size_;
};

TEST(TasksHaveToFitIntoTheBuffer) {
  FakeStore store;
  const S3Config config = store.Config();
  Engine engine(&config, MakeSmallConfig(), nullptr);
  const size_t size = engine.buffer_plan().BufferSize();
  store.Put("object", std::string(size, 'x'));
  ImpossibleSource too_long(Direction::kDownload, size + 1);
  EXPECT_ERROR(engine.Run(too_long), "doesn't fit");
  ImpossibleSource without_transfer(Direction::kNone, 1);
  EXPECT_ERROR(engine.Run(without_transfer), "doesn't fit");
  EXPECT(store.log().empty());

  const Objects objects = store.objects();
  ListSource largest(Direction::kDownload, &objects);
  engine.Run(largest);
  EXPECT_EQ(largest.finished(), 1U);
}

}  // namespace
}  // namespace verbs3
