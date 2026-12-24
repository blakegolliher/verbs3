// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Mixed uploads and downloads for a long time, with every byte verified.
// Every slot owns some objects. It keeps overwriting them with new contents and
// reads random ranges back, so stale, misplaced and missing data are noticed.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>

#include "counters.h"
#include "engine.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kObjectsPerSlot = 3;
constexpr double kReportInterval = 60;

class SoakSource : public Source {
 public:
  SoakSource(OwnedObjects& owned, const SoakSettings& settings, size_t slots)
      : owned_(owned),
        largest_(settings.largest_object),
        pool_size_(16 * largest_),
        pool_(pool_size_ + largest_),
        objects_(slots * kObjectsPerSlot) {
    for (size_t slot = 0; slot < slots; ++slot) {
      random_.emplace_back(slot + 1);
    }
    fillRandom(pool_.data(), pool_.size());
  }

  void Start(double seconds) {
    started_ = now();
    deadline_ = started_ + seconds;
  }

  bool next(Task& task, char*) override {
    if (now() >= deadline_ || wrong_ > 0) {
      return false;
    }
    std::mt19937_64& random = random_[task.slot];
    const size_t index =
        task.slot * kObjectsPerSlot + random() % kObjectsPerSlot;
    Object& object = objects_[index];
    task.file = index;
    task.req.bucket = owned_.bucket();
    task.req.key = owned_.Claim(std::to_string(index));
    if (object.size == 0 || random() % 2 == 0) {
      const size_t limit = random() % 4 == 0 ? largest_ / 256 : largest_;
      object.size = 1 + random() % limit;
      object.version = next_version_++;
      task.req.method = "PUT";
      task.transfer = Transfer::kUpload;
      task.len = object.size;
    } else {
      task.req.method = "GET";
      task.transfer = Transfer::kDownload;
      task.offset = random() % 2 == 0 ? 0 : random() % object.size;
      task.len = 1 + random() % (object.size - task.offset);
      task.req.headers = {
          {"Range", "bytes=" + std::to_string(task.offset) + "-" +
                        std::to_string(task.offset + task.len - 1)}};
    }
    return true;
  }

  bool needsFill(const Task& task) override { return task.req.method == "PUT"; }

  void fill(Task& task, char* buffer, S3Conn&) override {
    std::memcpy(buffer, Contents(objects_[task.file]), task.len);
  }

  // Comparing takes a while, so it runs on an I/O thread.
  FinishAction finish(Task&, const S3Response&, char*) override {
    return FinishAction::kDrain;
  }

  void drain(Task& task, char* buffer, S3Conn&) override {
    if (task.req.method == "PUT") {
      ++uploads_;
      uploaded_bytes_ += task.len;
    } else {
      const char* want = Contents(objects_[task.file]) + task.offset;
      if (std::memcmp(buffer, want, task.len) != 0) {
        ++wrong_;
        throw Error("WRONG DATA in " + task.req.key + ", offset " +
                    std::to_string(task.offset) + ", length " +
                    std::to_string(task.len));
      }
      ++verified_;
      verified_bytes_ += task.len;
    }
    const std::lock_guard lock(report_mutex_);
    if (now() >= next_report_) {
      next_report_ = now() + kReportInterval;
      Report();
    }
  }

  void Report() const {
    std::printf(
        "%5.0f s: %zu uploads (%s), %zu downloads verified (%s), %zu wrong\n",
        now() - started_, uploads_.load(), humanBytes(uploaded_bytes_).c_str(),
        verified_.load(), humanBytes(verified_bytes_).c_str(), wrong_.load());
    std::fflush(stdout);
  }

  size_t verified() const { return verified_; }

 private:
  struct Object {
    size_t size = 0;       // 0: never written
    uint64_t version = 0;  // decides the contents
  };

  const char* Contents(const Object& object) const {
    return &pool_[object.version * 1000003 * 8 % pool_size_];
  }

  OwnedObjects& owned_;
  const size_t largest_;
  const size_t pool_size_;
  std::vector<char> pool_;
  // A slot has one task at a time, and only that one uses its objects.
  std::vector<Object> objects_;
  std::vector<std::mt19937_64> random_;  // one per slot
  double started_ = 0;
  double deadline_ = 0;
  std::atomic<uint64_t> next_version_{1};
  std::atomic<size_t> uploads_{0};
  std::atomic<size_t> verified_{0};
  std::atomic<size_t> wrong_{0};
  std::atomic<uint64_t> uploaded_bytes_{0};
  std::atomic<uint64_t> verified_bytes_{0};
  std::mutex report_mutex_;
  double next_report_ = 0;  // guarded by report_mutex_
};

}  // namespace

bool RunSoakTest(const TestTarget& target, const SoakSettings& settings) {
  Engine engine(
      target.s3,
      MakeEngineConfig(target, settings.threads, settings.requests_per_thread,
                       settings.largest_object),
      &target.rdma);
  engine.openConnections(target.parent.bucket);
  OwnedObjects owned(target.s3, target.parent, "soak");
  SoakSource source(owned, settings, engine.slots());
  const std::vector<PortCounters> before = readCounters(target.nics);
  std::string error;
  source.Start(settings.seconds);
  try {
    printRetries(engine.run(source).retries);
  } catch (const Error& e) {
    error = e.what();
  }
  source.Report();
  if (!target.nics.empty()) {
    std::fputs(counterText(changesBetween(before, readCounters(target.nics)),
                           "this run")
                   .c_str(),
               stdout);
  }
  if (error.empty() && source.verified() == 0) {
    error = "no download was verified, so this run shows nothing";
  }
  if (!error.empty()) {
    std::printf("  FAIL  %s\n", error.c_str());
  }
  const bool clean = owned.DeleteAll();
  return error.empty() && clean;
}

}  // namespace verbs3
