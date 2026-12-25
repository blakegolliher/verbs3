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

namespace verbs3 {
namespace {

using Objects = std::map<std::string, std::string>;

// Uploads or downloads the given objects, one request for each.
class ListSource : public Source {
 public:
  // The objects must outlive this.
  ListSource(Transfer transfer, const Objects* objects)
      : transfer_(transfer), objects_(*objects) {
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
    task.request.method = transfer_ == Transfer::kUpload ? "PUT" : "GET";
    task.request.bucket = "bucket";
    task.request.key = key;
    task.transfer = transfer_;
    task.size = data.size();
    if (transfer_ == Transfer::kUpload) {
      std::copy(data.begin(), data.end(), buffer);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    if (transfer_ == Transfer::kDownload) {
      EXPECT(std::string(buffer, task.size) == objects_.at(task.request.key));
    }
    ++finished_;
    return FinishAction::kComplete;
  }

  size_t finished() const { return finished_; }

 private:
  const Transfer transfer_;
  const Objects& objects_;
  std::vector<std::string> keys_;
  std::atomic<size_t> next_{0};
  std::atomic<size_t> finished_{0};
};

EngineConfig SmallEngine() {
  EngineConfig config;
  config.buffers.threads = 1;
  config.buffers.concurrency = 2;
  config.buffers.request_size = 1 << 20;
  return config;
}

// There is no payload that RDMA could move, and a token for 0 bytes would
// be meaningless.
TEST(EmptyObjectsNeedNoToken) {
  FakeNic nic;
  const FakeStore store(&nic);
  const Objects objects = {{"empty", ""}, {"full", "some data here"}};
  const S3Config config = store.Config();
  Engine engine(&config, SmallEngine(), &nic);
  for (const Transfer transfer : {Transfer::kUpload, Transfer::kDownload}) {
    ListSource source(transfer, &objects);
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
  Engine engine(&config, SmallEngine(), &nic);

  ListSource upload(Transfer::kUpload, &objects);
  EXPECT_ERROR(engine.Run(upload), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("PUT"), 1U);
  EXPECT_EQ(store.log().front().headers.count("x-amz-rdma-token"), 1U);
  EXPECT_EQ(store.objects().at("object"), "");

  store.Put("object", "some data");
  ListSource download(Transfer::kDownload, &objects);
  EXPECT_ERROR(engine.Run(download), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("GET"), 1U);
  EXPECT_EQ(upload.finished() + download.finished(), 0U);
}

// A server can still be at work on a request whose connection has
// closed. That must not reach the buffer of another object.
TEST(LateRdmaReachesNoOtherObject) {
  FakeNic nic;
  FakeStore store(&nic);
  const Objects objects = {
      {"1", "the first"}, {"2", "the second"}, {"3", "the third"}};
  const S3Config config = store.Config();
  EngineConfig one_slot = SmallEngine();
  one_slot.buffers.concurrency = 1;
  one_slot.retry_delay = [](int) { return 0.001; };
  for (const Transfer transfer : {Transfer::kUpload, Transfer::kDownload}) {
    std::mutex mutex;
    std::optional<TokenInfo> lost;
    std::optional<size_t> late_bytes;
    store.set_faults([&](const StoreRequest& request) {
      const std::lock_guard lock(mutex);
      const std::optional<TokenInfo> token =
          ParseToken(request.Header("x-amz-rdma-token"));
      EXPECT(token.has_value());
      Fault fault;
      if (request.key == "2" && !lost) {
        lost = token;
        fault.apply = false;
        fault.answer = false;
      } else if (request.key == "3" && lost) {
        late_bytes = transfer == Transfer::kUpload ? nic.Read(*lost).size()
                                                   : nic.Write(*lost, "late");
      }
      return fault;
    });
    Engine engine(&config, one_slot, &nic);
    ListSource source(transfer, &objects);
    EXPECT_EQ(engine.Run(source).retries.requests, 1U);
    EXPECT_EQ(source.finished(), 3U);
    EXPECT(late_bytes.has_value());
    EXPECT_EQ(late_bytes.value_or(1), 0U);
  }
  EXPECT(store.objects() == objects);
}

TEST(DownloadOfAnEmptyObjectRefusesData) {
  FakeStore store;
  store.Put("object", "data");
  const Objects expected = {{"object", ""}};
  const S3Config config = store.Config();
  Engine engine(&config, SmallEngine(), nullptr);
  ListSource source(Transfer::kDownload, &expected);
  EXPECT_ERROR(engine.Run(source), "more than the expected 0 bytes");
  EXPECT_EQ(source.finished(), 0U);
}

// An engine without registered buffers can't start to use RDMA. It must
// say so, because going on over TCP would look like a success of RDMA.
TEST(RdmaNeedsRegisteredBuffers) {
  const FakeStore store;
  const Objects objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(&config, SmallEngine(), nullptr);
  EXPECT_ERROR(engine.SetTransport(Transport::kRdma), "no RDMA");
  EXPECT(store.log().empty());

  engine.SetTransport(Transport::kTcp);
  ListSource source(Transfer::kUpload, &objects);
  engine.Run(source);
  EXPECT_EQ(source.finished(), 1U);
  EXPECT(store.objects() == objects);
}

TEST(TransportCanChangeBetweenRuns) {
  FakeNic nic;
  const FakeStore store(&nic);
  const Objects objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(&config, SmallEngine(), &nic);  // Starts with RDMA.
  ListSource first(Transfer::kUpload, &objects);
  engine.Run(first);
  engine.SetTransport(Transport::kTcp);
  ListSource second(Transfer::kUpload, &objects);
  engine.Run(second);
  engine.SetTransport(Transport::kRdma);
  ListSource third(Transfer::kDownload, &objects);
  engine.Run(third);

  const std::vector<StoreRequest> log = store.log();
  EXPECT_EQ(log.size(), 3U);
  EXPECT_EQ(log.at(0).headers.count("x-amz-rdma-token"), 1U);
  EXPECT_EQ(log.at(1).headers.count("x-amz-rdma-token"), 0U);
  EXPECT_EQ(log.at(2).headers.count("x-amz-rdma-token"), 1U);
}

// "bench --compare" starts with RDMA. It must not matter which one is first.
TEST(BenchmarksCanMeasureTheTransportsInAnyOrder) {
  for (const Transport first : {Transport::kRdma, Transport::kTcp}) {
    FakeNic nic;
    const FakeStore store(&nic);
    const S3Config config = store.Config();
    const EngineConfig engine_config = SmallEngine();
    Engine engine(&config, engine_config, &nic);
    BenchSource::Setup setup;
    setup.capacity = 4;
    setup.object_size = 4096;
    setup.slots = engine.slots();
    BenchSource source({"bucket", "prefix/"}, setup);
    const Transport second =
        first == Transport::kRdma ? Transport::kTcp : Transport::kRdma;
    size_t logged = 0;
    for (const Transport transport : {first, second}) {
      for (const Transfer direction :
           {Transfer::kUpload, Transfer::kDownload}) {
        engine.SetTransport(transport);
        source.StartPhase(direction, /*warmup=*/0, /*seconds=*/0.05);
        engine.Run(source);
        const PhaseCounts counts = source.Counts();
        EXPECT(counts.requests > 0);
        EXPECT_EQ(counts.bytes, counts.requests * setup.object_size);

        const std::vector<StoreRequest> log = store.log();
        EXPECT(log.size() >= logged + counts.requests);
        for (; logged < log.size(); ++logged) {
          EXPECT_EQ(log[logged].method,
                    direction == Transfer::kUpload ? "PUT" : "GET");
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
  ImpossibleSource(Transfer transfer, size_t size)
      : transfer_(transfer), size_(size) {}

  bool Next(Task& task, char* /*buffer*/) override {
    task.request.method = "GET";
    task.request.bucket = "bucket";
    task.request.key = "object";
    task.transfer = transfer_;
    task.size = size_;
    return true;
  }

 private:
  const Transfer transfer_;
  const size_t size_;
};

TEST(TasksHaveToFitIntoTheBuffer) {
  FakeStore store;
  const S3Config config = store.Config();
  Engine engine(&config, SmallEngine(), nullptr);
  const size_t size = engine.buffers().BufferSize();
  store.Put("object", std::string(size, 'x'));
  ImpossibleSource too_long(Transfer::kDownload, size + 1);
  EXPECT_ERROR(engine.Run(too_long), "doesn't fit");
  ImpossibleSource without_transfer(Transfer::kNone, 1);
  EXPECT_ERROR(engine.Run(without_transfer), "doesn't fit");
  EXPECT(store.log().empty());

  const Objects objects = store.objects();
  ListSource largest(Transfer::kDownload, &objects);
  engine.Run(largest);
  EXPECT_EQ(largest.finished(), 1U);
}

}  // namespace
}  // namespace verbs3
