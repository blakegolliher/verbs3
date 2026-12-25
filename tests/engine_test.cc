// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The engine against a fake store and a fake NIC.
#include "engine.h"

#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// Uploads or downloads the given objects, one request for each.
class ListSource : public Source {
 public:
  ListSource(Transfer transfer, std::map<std::string, std::string>& objects)
      : transfer_(transfer), objects_(objects) {
    for (const auto& [key, data] : objects) {
      keys_.push_back(key);
    }
  }

  bool Next(Task& task, char* buffer) override {
    const size_t i = next_++;
    if (i >= keys_.size()) {
      return false;
    }
    const std::string& data = objects_.at(keys_[i]);
    task.req.method = transfer_ == Transfer::kUpload ? "PUT" : "GET";
    task.req.bucket = "bucket";
    task.req.key = keys_[i];
    task.transfer = transfer_;
    task.len = data.size();
    if (transfer_ == Transfer::kUpload) {
      std::memcpy(buffer, data.data(), data.size());
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response&, char* buffer) override {
    if (transfer_ == Transfer::kDownload) {
      EXPECT(std::string(buffer, task.len) == objects_.at(task.req.key));
    }
    ++finished_;
    return FinishAction::kComplete;
  }

  size_t finished() const { return finished_; }

 private:
  const Transfer transfer_;
  const std::map<std::string, std::string>& objects_;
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

// W02: there is no payload that RDMA could move, and a token for 0 bytes would
// be meaningless.
TEST(EmptyObjectsNeedNoToken) {
  FakeNic nic;
  FakeStore store(&nic);
  std::map<std::string, std::string> objects = {{"empty", ""},
                                                {"full", "some data here"}};
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), &nic);
  for (const Transfer transfer : {Transfer::kUpload, Transfer::kDownload}) {
    ListSource source(transfer, objects);
    engine.Run(source);
    EXPECT_EQ(source.finished(), 2u);
  }
  EXPECT(store.objects() == objects);
  EXPECT_EQ(store.log().size(), 4u);
  for (const StoreRequest& request : store.log()) {
    EXPECT_EQ(request.headers.count("x-amz-rdma-token"),
              request.key == "full" ? 1u : 0u);
  }
}

// W07.04: such a server stores the empty body and answers 200 with an ETag.
TEST(ServerThatIgnoresTheTokenIsNoticed) {
  FakeNic nic;
  FakeStore store;  // without the NIC
  std::map<std::string, std::string> objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), &nic);

  ListSource upload(Transfer::kUpload, objects);
  EXPECT_ERROR(engine.Run(upload), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("PUT"), 1u);
  EXPECT_EQ(store.log()[0].headers.count("x-amz-rdma-token"), 1u);
  EXPECT_EQ(store.objects().at("object"), "");

  store.Put("object", "some data");
  ListSource download(Transfer::kDownload, objects);
  EXPECT_ERROR(engine.Run(download), "it ignored the RDMA token");
  EXPECT_EQ(store.Count("GET"), 1u);
  EXPECT_EQ(upload.finished() + download.finished(), 0u);
}

// W08.02: a server can still be at work on a request whose connection has
// closed. That must not reach the buffer of another object.
TEST(LateRdmaReachesNoOtherObject) {
  FakeNic nic;
  FakeStore store(&nic);
  std::map<std::string, std::string> objects = {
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
      TokenInfo token;
      EXPECT(DecodeToken(request.headers.at("x-amz-rdma-token"), token));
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
    Engine engine(config, one_slot, &nic);
    ListSource source(transfer, objects);
    EXPECT_EQ(engine.Run(source).retries.requests, 1u);
    EXPECT_EQ(source.finished(), 3u);
    EXPECT(late_bytes.has_value());
    EXPECT_EQ(late_bytes.value_or(1), 0u);
  }
  EXPECT(store.objects() == objects);
}

// W02
TEST(DownloadOfAnEmptyObjectRefusesData) {
  FakeStore store;
  store.Put("object", "data");
  std::map<std::string, std::string> expected = {{"object", ""}};
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), nullptr);
  ListSource source(Transfer::kDownload, expected);
  EXPECT_ERROR(engine.Run(source), "more than the expected 0 bytes");
  EXPECT_EQ(source.finished(), 0u);
}

// W19.01: an engine without registered buffers can't start to use RDMA. It must
// say so, because going on over TCP would look like a success of RDMA.
TEST(RdmaNeedsRegisteredBuffers) {
  FakeStore store;
  std::map<std::string, std::string> objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), nullptr);
  EXPECT_ERROR(engine.SetTransport(Transport::kRdma), "no RDMA");
  EXPECT(store.log().empty());

  engine.SetTransport(Transport::kTcp);
  ListSource source(Transfer::kUpload, objects);
  engine.Run(source);
  EXPECT_EQ(source.finished(), 1u);
  EXPECT(store.objects() == objects);
}

TEST(TransportCanChangeBetweenRuns) {
  FakeNic nic;
  FakeStore store(&nic);
  std::map<std::string, std::string> objects = {{"object", "some data"}};
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), &nic);  // starts with RDMA
  ListSource first(Transfer::kUpload, objects);
  engine.Run(first);
  engine.SetTransport(Transport::kTcp);
  ListSource second(Transfer::kUpload, objects);
  engine.Run(second);
  engine.SetTransport(Transport::kRdma);
  ListSource third(Transfer::kDownload, objects);
  engine.Run(third);

  const std::vector<StoreRequest> log = store.log();
  EXPECT_EQ(log.size(), 3u);
  EXPECT_EQ(log.at(0).headers.count("x-amz-rdma-token"), 1u);
  EXPECT_EQ(log.at(1).headers.count("x-amz-rdma-token"), 0u);
  EXPECT_EQ(log.at(2).headers.count("x-amz-rdma-token"), 1u);
}

// Hands out one task that no slot can do.
class ImpossibleSource : public Source {
 public:
  ImpossibleSource(Transfer transfer, size_t len)
      : transfer_(transfer), len_(len) {}
  bool Next(Task& task, char*) override {
    task.req.method = "GET";
    task.req.bucket = "bucket";
    task.req.key = "object";
    task.transfer = transfer_;
    task.len = len_;
    return true;
  }

 private:
  const Transfer transfer_;
  const size_t len_;
};

// W19.01
TEST(TasksHaveToFitIntoTheBuffer) {
  FakeStore store;
  const S3Config config = store.Config();
  Engine engine(config, SmallEngine(), nullptr);
  const size_t size = engine.buffers().BufferSize();
  store.Put("object", std::string(size, 'x'));
  ImpossibleSource too_long(Transfer::kDownload, size + 1);
  EXPECT_ERROR(engine.Run(too_long), "doesn't fit");
  ImpossibleSource without_transfer(Transfer::kNone, 1);
  EXPECT_ERROR(engine.Run(without_transfer), "doesn't fit");
  EXPECT(store.log().empty());

  std::map<std::string, std::string> objects = store.objects();
  ListSource largest(Transfer::kDownload, objects);
  engine.Run(largest);
  EXPECT_EQ(largest.finished(), 1u);
}

}  // namespace
}  // namespace verbs3
