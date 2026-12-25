// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes some of the server's RDMA operations fail, and looks whether the engine
// notices every time. One request in five gets a token that claims the whole
// buffer although only a part of it, or nothing, is registered. The server can
// then move only that part. All data is compared byte for byte at the end.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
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

// Enough to get through all the faults.
constexpr int kAttempts = 20;

const char* MethodOf(Transfer direction) {
  return direction == Transfer::kUpload ? "PUT" : "GET";
}

// Knows for every buffer whether the token of its latest request was a bad one.
// So an accepted request can be matched to its own token, and a retry somewhere
// else can't make up for a fault that went unnoticed.
class Sabotage {
 public:
  // Counts a request, and returns whether its token has to be a bad one.
  bool Next() { return ++requests_ % 5 == 3; }

  void Record(const char* buffer, size_t nic, bool is_bad) {
    const std::lock_guard lock(mutex_);
    latest_is_bad_[buffer] = is_bad;
    if (is_bad) {
      ++injected_[nic];
    }
  }

  // Has to be called when the engine has accepted the latest request of this
  // buffer.
  void Accepted(const char* buffer) {
    const std::lock_guard lock(mutex_);
    if (latest_is_bad_.at(buffer)) {
      ++unnoticed_;
    }
  }

  void Reset() {
    const std::lock_guard lock(mutex_);
    requests_ = 0;
    unnoticed_ = 0;
    injected_.clear();
  }

  // Prints the result of a phase. Returns true if there were faults on every
  // NIC and none was taken for a success.
  bool Passed(Transfer direction, size_t nic_count) const {
    const std::lock_guard lock(mutex_);
    const bool has_passed = unnoticed_ == 0 && injected_.size() == nic_count;
    std::printf("  %s  %s: %d requests, %d faults went unnoticed\n",
                has_passed ? "ok  " : "FAIL", MethodOf(direction),
                requests_.load(), unnoticed_);
    for (const auto& [nic, count] : injected_) {
      std::printf("        %d faults through NIC %zu\n", count, nic);
    }
    return has_passed;
  }

 private:
  std::atomic<int> requests_{0};
  // Guards everything below.
  mutable std::mutex mutex_;
  std::map<const char*, bool> latest_is_bad_;
  // By NIC.
  std::map<size_t, int> injected_;
  int unnoticed_ = 0;
};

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
      partial_.push_back({part, real->RegisterBuffer(buffer, part)});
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
    for (const auto& [size, registration] : partial_) {
      registration->Revoke();
    }
  }

  std::string Token(uint64_t offset, uint64_t size, size_t nic) override {
    const bool is_bad = sabotage_.Next();
    sabotage_.Record(buffer_, nic, is_bad);
    return is_bad ? BadToken(size, nic) : good_->Token(offset, size, nic);
  }

 private:
  // Returns a token for memory that isn't registered, or only its beginning is.
  std::string BadToken(uint64_t claimed_size, size_t nic) const {
    static std::atomic<size_t> next_kind{0};
    const size_t kind = next_kind++ % (partial_.size() + 1);
    std::string token = revoked_[nic];
    if (kind < partial_.size()) {
      const auto& [size, registration] = partial_[kind];
      token = registration->Token(/*offset=*/0, size, nic);
    }
    TokenInfo claim = ParseToken(token).value();
    claim.size = static_cast<uint32_t>(claimed_size);
    return FormatToken(claim);
  }

  Sabotage& sabotage_;
  const char* const buffer_;
  std::unique_ptr<RdmaBuffer> good_;
  std::vector<std::pair<uint64_t, std::unique_ptr<RdmaBuffer>>> partial_;
  // By NIC.
  std::vector<std::string> revoked_;
};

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
  int Mtu(size_t nic) const override { return real_.Mtu(nic); }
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

  void Start(Transfer direction) {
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
    task.transfer = direction_;
    task.size = settings_.object_size;
    task.item = index;
    task.attempts = kAttempts;
    if (direction_ == Transfer::kUpload) {
      std::memcpy(buffer, Contents(index), task.size);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& /*response*/,
                      char* buffer) override {
    ++accepted_;
    sabotage_.Accepted(buffer);
    if (direction_ == Transfer::kDownload &&
        std::memcmp(buffer, Contents(task.item), task.size) != 0) {
      ++wrong_;
    }
    return FinishAction::kComplete;
  }

  bool AllAccepted() const { return accepted_ == settings_.objects; }
  size_t wrong() const { return wrong_; }

 private:
  const char* Contents(size_t index) const {
    return &data_[sizeof(uint64_t) * index];
  }

  OwnedObjects& owned_;
  Sabotage& sabotage_;
  const FaultsSettings settings_;
  std::vector<char> data_;
  Transfer direction_ = Transfer::kUpload;
  std::atomic<size_t> next_object_{0};
  std::atomic<size_t> accepted_{0};
  std::atomic<size_t> wrong_{0};
};

}  // namespace

bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings) {
  const size_t nic_count = std::max<size_t>(1, target.nics->size());
  Sabotage sabotage;
  FaultyRdma faulty(target.rdma, &sabotage, settings.object_size, nic_count);
  Engine engine(
      target.s3,
      MakeEngineConfig(target, settings.threads, settings.requests_per_thread,
                       settings.object_size),
      &faulty);
  OwnedObjects owned(target.s3, target.parent, "faults");
  ObjectSource source(&owned, &sabotage, settings);
  bool has_passed = true;
  try {
    for (const Transfer direction : {Transfer::kUpload, Transfer::kDownload}) {
      sabotage.Reset();
      source.Start(direction);
      engine.Run(source);
      has_passed = sabotage.Passed(direction, nic_count) &&
                   source.AllAccepted() && has_passed;
    }
    std::printf("  %s  %zu of %zu objects are wrong\n",
                source.wrong() == 0 ? "ok  " : "FAIL", source.wrong(),
                settings.objects);
    has_passed = has_passed && source.wrong() == 0;
  } catch (const Error& e) {
    std::printf("  FAIL  %s\n", e.what());
    has_passed = false;
  }
  return owned.DeleteAll() && has_passed;
}

}  // namespace verbs3
