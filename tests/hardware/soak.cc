// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/soak.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <variant>
#include <vector>

#include "counters.h"
#include "engine.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "nic.h"
#include "protocol.h"
#include "run_stats.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "source.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kObjectsPerSlot = 3;
constexpr double kReportSeconds = 60;

// Decides what happens next, until the time is over or something is wrong.
class SoakSource : public Source {
 public:
  // The first two must outlive this.
  SoakSource(OwnedObjects* owned, const std::vector<Nic>* nics,
             const SoakSettings& settings, size_t slot_count)
      : owned_(*owned),
        nics_(*nics),
        payloads_(nics->size()),
        largest_(settings.largest_object),
        pool_size_(16 * largest_),
        pool_(pool_size_ + largest_),
        objects_(slot_count * kObjectsPerSlot) {
    for (size_t slot = 0; slot < slot_count; ++slot) {
      random_.emplace_back(slot + 1);
    }
    FillRandom(pool_.data(), pool_.size());
  }

  // Has to be called right before the run.
  void Start(double seconds) {
    start_ = Now();
    deadline_ = start_ + seconds;
  }

  bool Next(Task& task, char* /*buffer*/) override {
    if (Now() >= deadline_ || wrong_ > 0) {
      return false;
    }
    std::mt19937_64& random = random_[task.slot];
    task.item = task.slot * kObjectsPerSlot + random() % kObjectsPerSlot;
    task.request.bucket = owned_.bucket();
    task.request.key = owned_.Claim(std::to_string(task.item));
    const bool is_written = objects_[task.item].size > 0;
    if (!is_written || random() % 2 == 0) {
      PrepareUpload(random, task);
    } else {
      PrepareDownload(random, task);
    }
    return true;
  }

  bool NeedsFill(const Task& task) const override {
    return task.direction == Direction::kUpload;
  }

  void Fill(Task& task, char* buffer, S3Connection& /*control*/) override {
    std::memcpy(buffer, Contents(objects_[task.item]), task.size);
  }

  // Comparing takes a while, so it runs on an I/O thread.
  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* /*buffer*/) override {
    CountNic(task.request);
    return FinishAction::kDrain;
  }

  void Drain(Task& task, char* buffer, S3Connection& /*control*/) override {
    if (task.direction == Direction::kUpload) {
      ++uploads_;
      uploaded_bytes_ += task.size;
    } else {
      Verify(task, buffer);
    }
    const std::lock_guard lock(report_mutex_);
    if (Now() >= next_report_) {
      next_report_ = Now() + kReportSeconds;
      Report();
    }
  }

  // Prints what was done so far.
  void Report() const {
    std::printf(
        "%5.0f s: %zu uploads (%s), %zu downloads verified (%s), %zu wrong\n",
        Now() - start_, uploads_.load(), HumanBytes(uploaded_bytes_).c_str(),
        verified_.load(), HumanBytes(verified_bytes_).c_str(), wrong_.load());
    std::fflush(stdout);
  }

  // Returns how many downloads had the right data.
  size_t verified() const { return verified_; }
  // Throws Error if there is a NIC through which nothing moved.
  void RequireEveryNic() const {
    for (size_t i = 0; i < nics_.size(); ++i) {
      if (payloads_[i] == 0) {
        throw Error("no payload moved through " + nics_[i].ibdev + " (" +
                    nics_[i].ipv4 + "), so this run shows nothing about it");
      }
    }
  }

 private:
  // What the bucket has under one of the keys.
  struct Object {
    // 0 if it was never written.
    size_t size = 0;
    // Decides the contents.
    uint64_t version = 0;
  };

  // Gives the object of the task new contents. Some are small.
  void PrepareUpload(std::mt19937_64& random, Task& task) {
    const size_t limit = random() % 4 == 0 ? largest_ / 256 : largest_;
    Object& object = objects_[task.item];
    object.size = 1 + random() % limit;
    object.version = next_version_++;
    task.request.method = "PUT";
    task.direction = Direction::kUpload;
    task.size = object.size;
  }

  // Asks for the object of the task, or for a range of it.
  void PrepareDownload(std::mt19937_64& random, Task& task) {
    const size_t object_size = objects_[task.item].size;
    task.request.method = "GET";
    task.direction = Direction::kDownload;
    task.offset = random() % 2 == 0 ? 0 : random() % object_size;
    task.size = 1 + random() % (object_size - task.offset);
    task.request.headers = {
        {"Range", "bytes=" + std::to_string(task.offset) + "-" +
                      std::to_string(task.offset + task.size - 1)}};
  }

  // Counts a payload that moved for the NIC that its token names.
  void CountNic(const S3Request& request) {
    const auto* const rdma = std::get_if<RdmaTransfer>(&request.payload);
    const std::optional<TokenInfo> token =
        rdma == nullptr ? std::nullopt : ParseToken(rdma->token);
    for (size_t i = 0; token && i < nics_.size(); ++i) {
      if (token->gid == GidOf(nics_[i].ipv4)) {
        ++payloads_[i];
      }
    }
  }

  // Throws Error if a download isn't what was uploaded.
  void Verify(const Task& task, const char* buffer) {
    const char* const expected = Contents(objects_[task.item]) + task.offset;
    if (std::memcmp(buffer, expected, task.size) != 0) {
      ++wrong_;
      throw Error("WRONG DATA in " + task.request.key + ", offset " +
                  std::to_string(task.offset) + ", length " +
                  std::to_string(task.size));
    }
    ++verified_;
    verified_bytes_ += task.size;
  }

  // Returns the data of an object. That of its next version starts elsewhere in
  // the pool, by a prime number of words, so that it takes long until one comes
  // again.
  const char* Contents(const Object& object) const {
    constexpr uint64_t kStride = 1'000'003 * sizeof(uint64_t);
    return &pool_[object.version * kStride % pool_size_];
  }

  OwnedObjects& owned_;
  const std::vector<Nic>& nics_;
  // How many payloads moved through each of them.
  std::vector<std::atomic<size_t>> payloads_;
  const size_t largest_;
  const size_t pool_size_;
  std::vector<char> pool_;
  // A slot has one task at a time, and only that one uses its objects.
  std::vector<Object> objects_;
  // One for each slot.
  std::vector<std::mt19937_64> random_;
  double start_ = 0;
  double deadline_ = 0;
  std::atomic<uint64_t> next_version_{1};
  std::atomic<size_t> uploads_{0};
  std::atomic<size_t> verified_{0};
  std::atomic<size_t> wrong_{0};
  std::atomic<uint64_t> uploaded_bytes_{0};
  std::atomic<uint64_t> verified_bytes_{0};
  std::mutex report_mutex_;
  // Guarded by report_mutex_.
  double next_report_ = 0;
};

}  // namespace

bool RunSoakTest(const TestTarget& target, const SoakSettings& settings) {
  Engine engine(
      target.s3,
      MakeEngineConfig(target, settings.threads, settings.requests_per_thread,
                       settings.largest_object, /*registrations=*/1),
      target.rdma);
  engine.OpenConnections(target.parent.bucket);
  OwnedObjects owned(target.s3, target.parent, "soak");
  SoakSource source(&owned, target.nics, settings, engine.slots());
  const std::vector<PortCounters> before = ReadCounters(*target.nics);
  const auto report = [&] {
    source.Report();
    const std::vector<PortChanges> changes =
        ChangesBetween(before, ReadCounters(*target.nics));
    std::fputs(CounterText(changes, "this run").c_str(), stdout);
  };
  return RunAndDelete(owned, [&] {
    source.Start(settings.seconds);
    try {
      PrintRetries(engine.Run(source).retries);
    } catch (...) {
      report();  // What it did until then is worth knowing, too.
      throw;
    }
    report();
    if (source.verified() == 0) {
      throw Error("no download was verified, so this run shows nothing");
    }
    source.RequireEveryNic();
    return true;
  });
}

}  // namespace verbs3
