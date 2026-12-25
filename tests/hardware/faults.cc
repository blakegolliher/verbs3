// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/faults.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "engine.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "protocol.h"
#include "rdma.h"
#include "s3_message.h"
#include "source.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kPage = 4096;

// One request in so many gets a bad token.
constexpr int kRequestsPerFault = 5;

// Enough to get through all the faults.
constexpr int kAttempts = 20;

// Returns the HTTP method that moves data in this direction.
const char* MethodOf(Direction direction) {
  return direction == Direction::kUpload ? "PUT" : "GET";
}

// Knows for every buffer whether the token of its latest request was a bad one.
// So an accepted request can be matched to its own token, and a retry somewhere
// else can't make up for a fault that went unnoticed. Any thread can call the
// functions.
class Sabotage {
 public:
  Sabotage() = default;
  Sabotage(const Sabotage&) = delete;
  Sabotage& operator=(const Sabotage&) = delete;

  // Counts a request that uses this buffer and this NIC. Returns true if its
  // token has to be a bad one. Every NIC has its own share of them.
  bool Next(const char* buffer, size_t nic_index) {
    const std::lock_guard lock(mutex_);
    Requests& requests = requests_[nic_index];
    // Not the first one, so that some requests succeed before.
    const bool is_bad = requests.total % kRequestsPerFault == 2;
    ++requests.total;
    requests.bad += is_bad ? 1 : 0;
    latest_is_bad_[buffer] = is_bad;
    return is_bad;
  }

  // Returns the number of the next fault, so that the kinds of faults take
  // turns, whichever buffer has them.
  size_t NumberOfFault() { return next_fault_++; }

  // Has to be called when the engine has accepted the latest request of this
  // buffer.
  void Accepted(const char* buffer) {
    const std::lock_guard lock(mutex_);
    if (latest_is_bad_.at(buffer)) {
      ++unnoticed_;
    }
  }

  // Has to be called before each phase.
  void Reset() {
    const std::lock_guard lock(mutex_);
    unnoticed_ = 0;
    requests_.clear();
  }

  // Prints the result of a phase. Returns true if there were faults on every
  // NIC and none was taken for a success.
  bool ReportPhase(Direction direction, size_t nic_count) const {
    const std::lock_guard lock(mutex_);
    size_t nics_with_faults = 0;
    for (const auto& [nic, requests] : requests_) {
      nics_with_faults += requests.bad > 0 ? 1 : 0;
      std::printf("        %s through NIC %zu: %d requests, %d faults\n",
                  MethodOf(direction), nic, requests.total, requests.bad);
    }
    const bool has_passed = unnoticed_ == 0 && nics_with_faults == nic_count;
    std::printf(
        "  %s  %s: %d faults went unnoticed, %zu of %zu NICs had faults\n",
        has_passed ? "ok  " : "FAIL", MethodOf(direction), unnoticed_,
        nics_with_faults, nic_count);
    return has_passed;
  }

 private:
  // What went through one NIC.
  struct Requests {
    int total = 0;
    int bad = 0;
  };

  std::atomic<size_t> next_fault_{0};

  // Guards everything below.
  mutable std::mutex mutex_;
  std::map<const char*, bool> latest_is_bad_;
  // By NIC.
  std::map<size_t, Requests> requests_;
  int unnoticed_ = 0;
};

// How often FaultyBuffer has the whole buffer registered at the same time, or
// parts that add up to it, rounded up.
constexpr size_t kRegistrationsPerBuffer = 3;

// A registered buffer whose tokens are bad now and then.
class FaultyBuffer : public RdmaBuffer {
 public:
  // The first two must outlive this.
  FaultyBuffer(Rdma* real, Sabotage* sabotage, char* buffer, uint64_t size,
               size_t payload, size_t nic_count)
      : sabotage_(*sabotage),
        buffer_(buffer),
        good_(real->RegisterBuffer(buffer, size)) {
    // All but the last page, one half, a single page.
    for (const uint64_t part : {payload - kPage, payload / 2, kPage}) {
      partial_.push_back(
          {.size = part, .registration = real->RegisterBuffer(buffer, part)});
    }
    const std::unique_ptr<RdmaBuffer> revoked =
        real->RegisterBuffer(buffer, kPage);
    for (size_t nic = 0; nic < nic_count; ++nic) {
      revoked_.push_back(revoked->Token(/*offset=*/0, kPage, nic));
    }
  }
  FaultyBuffer(const FaultyBuffer&) = delete;
  FaultyBuffer& operator=(const FaultyBuffer&) = delete;

  void Revoke() override {
    good_->Revoke();
    for (const Part& part : partial_) {
      part.registration->Revoke();
    }
  }

  std::string Token(uint64_t offset, uint64_t size,
                    size_t nic_index) const override {
    return sabotage_.Next(buffer_, nic_index)
               ? BadToken(size, nic_index)
               : good_->Token(offset, size, nic_index);
  }

 private:
  // A registration of the first bytes of the buffer.
  struct Part {
    uint64_t size = 0;
    std::unique_ptr<RdmaBuffer> registration;
  };

  // Returns a token for memory that isn't registered, or only its beginning is.
  std::string BadToken(uint64_t claimed_size, size_t nic_index) const {
    const size_t kind = sabotage_.NumberOfFault() % (partial_.size() + 1);
    std::string token = revoked_[nic_index];
    if (kind < partial_.size()) {
      const Part& part = partial_[kind];
      token = part.registration->Token(/*offset=*/0, part.size, nic_index);
    }
    TokenInfo claim = ParseToken(token).value();
    claim.size = static_cast<uint32_t>(claimed_size);
    return FormatToken(claim);
  }

  Sabotage& sabotage_;
  const char* const buffer_;
  std::unique_ptr<RdmaBuffer> good_;
  std::vector<Part> partial_;
  // By NIC.
  std::vector<std::string> revoked_;
};

// The real NICs, with buffers that aren't always what their tokens claim.
class FaultyRdma : public Rdma {
 public:
  // The first two must outlive this.
  FaultyRdma(Rdma* real, Sabotage* sabotage, size_t payload, size_t nic_count)
      : real_(*real),
        sabotage_(*sabotage),
        payload_(payload),
        nic_count_(nic_count) {}

  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                             uint64_t size) override {
    return std::make_unique<FaultyBuffer>(&real_, &sabotage_,
                                          static_cast<char*>(data), size,
                                          payload_, nic_count_);
  }
  int Mtu(size_t nic_index) const override { return real_.Mtu(nic_index); }
  std::string Describe() const override { return "faulty " + real_.Describe(); }

 private:
  Rdma& real_;
  Sabotage& sabotage_;
  const size_t payload_;
  const size_t nic_count_;
};

// Writes or reads every object once.
class ObjectSource : public Source {
 public:
  // The first two must outlive this.
  ObjectSource(OwnedObjects* owned, Sabotage* sabotage,
               const FaultsSettings& settings)
      : owned_(*owned),
        sabotage_(*sabotage),
        settings_(settings),
        data_(settings.object_size + sizeof(uint64_t) * settings.objects) {
    FillRandom(data_.data(), data_.size());
  }

  // Has to be called before each run.
  void Start(Direction direction) {
    direction_ = direction;
    next_object_ = 0;
    accepted_ = 0;
  }

  bool Next(Task& task, char* buffer) override {
    const size_t index = next_object_++;
    if (index >= settings_.objects) {
      return false;
    }
    task.request.method = MethodOf(direction_);
    task.request.bucket = owned_.bucket();
    task.request.key = owned_.Claim(std::to_string(index));
    task.direction = direction_;
    task.size = settings_.object_size;
    task.item = index;
    task.max_attempts = kAttempts;
    if (direction_ == Direction::kUpload) {
      std::memcpy(buffer, Contents(index), task.size);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    ++accepted_;
    sabotage_.Accepted(buffer);
    if (direction_ == Direction::kDownload &&
        std::memcmp(buffer, Contents(task.item), task.size) != 0) {
      ++wrong_;
    }
    return FinishAction::kComplete;
  }

  // Returns how many requests of this run had a success that the engine
  // accepted.
  size_t accepted() const { return accepted_; }
  // Returns how many downloads had other data than the upload.
  size_t wrong() const { return wrong_; }

 private:
  // Returns the data of an object. It differs from that of all others.
  const char* Contents(size_t index) const {
    return &data_[sizeof(uint64_t) * index];
  }

  OwnedObjects& owned_;
  Sabotage& sabotage_;
  const FaultsSettings settings_;
  std::vector<char> data_;
  Direction direction_ = Direction::kUpload;
  std::atomic<size_t> next_object_{0};
  std::atomic<size_t> accepted_{0};
  std::atomic<size_t> wrong_{0};
};

}  // namespace

bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings) {
  const size_t nic_count = target.nics->size();
  Sabotage sabotage;
  FaultyRdma faulty(target.rdma, &sabotage, settings.object_size, nic_count);
  Engine engine(
      target.s3,
      MakeEngineConfig(target, settings.threads, settings.requests_per_thread,
                       settings.object_size, kRegistrationsPerBuffer),
      &faulty);
  OwnedObjects owned(target.s3, target.parent, "faults");
  ObjectSource source(&owned, &sabotage, settings);
  return RunAndDelete(owned, [&] {
    bool has_passed = true;
    for (const Direction direction :
         {Direction::kUpload, Direction::kDownload}) {
      sabotage.Reset();
      source.Start(direction);
      engine.Run(source);
      has_passed = sabotage.ReportPhase(direction, nic_count) && has_passed;
      if (source.accepted() != settings.objects) {
        throw Error(StrFormat("only %zu of %zu objects were moved",
                              source.accepted(), settings.objects));
      }
    }
    const bool is_right = source.wrong() == 0;
    std::printf("  %s  %zu of %zu objects are wrong\n",
                is_right ? "ok  " : "FAIL", source.wrong(), settings.objects);
    return has_passed && is_right;
  });
}

}  // namespace verbs3
