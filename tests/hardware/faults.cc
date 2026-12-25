// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes some of the server's RDMA operations fail, and looks whether the engine
// notices every time. One request in five gets a token that claims the whole
// buffer although only a part of it, or nothing, is registered. The server can
// then move only that part. All data is compared byte for byte at the end.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include "engine.h"
#include "hardware/hardware_tests.h"
#include "hardware/owned_objects.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kPage = 4096;

// Knows for every buffer whether the token of its latest request was a bad one.
// So an accepted request can be matched to its own token, and a retry somewhere
// else can't make up for a fault that went unnoticed.
class Sabotage {
 public:
  // Counts a request, and decides whether its token has to be a bad one.
  bool Next() { return ++requests_ % 5 == 3; }

  void Record(const char* buffer, size_t nic, bool bad) {
    const std::lock_guard lock(mutex_);
    latest_is_bad_[buffer] = bad;
    if (bad) {
      ++injected_[nic];
    }
  }

  // Call when the engine has accepted the latest request of this buffer.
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

  // Prints the result of a phase. True if there were faults on every NIC and
  // none was taken for a success.
  bool Passed(const char* method, size_t nics) const {
    const std::lock_guard lock(mutex_);
    const bool ok = unnoticed_ == 0 && injected_.size() == nics;
    std::printf("  %s  %s: %d requests, %d faults went unnoticed\n",
                ok ? "ok  " : "FAIL", method, requests_.load(), unnoticed_);
    for (const auto& [nic, count] : injected_) {
      std::printf("        %d faults through NIC %zu\n", count, nic);
    }
    return ok;
  }

 private:
  std::atomic<int> requests_{0};
  mutable std::mutex mutex_;  // guards the rest
  std::map<const char*, bool> latest_is_bad_;
  std::map<size_t, int> injected_;  // by NIC
  int unnoticed_ = 0;
};

class FaultyBuffer : public RdmaBuffer {
 public:
  FaultyBuffer(Rdma& real, Sabotage& sabotage, char* buffer, uint64_t size,
               size_t payload, size_t nics)
      : sabotage_(sabotage),
        buffer_(buffer),
        good_(real.RegisterBuffer(buffer, size)) {
    // All but the last page, one half, a single page
    for (const uint64_t part : {payload - kPage, payload / 2, kPage}) {
      partial_.push_back({part, real.RegisterBuffer(buffer, part)});
    }
    const auto revoked = real.RegisterBuffer(buffer, kPage);
    for (size_t nic = 0; nic < nics; ++nic) {
      revoked_.push_back(revoked->Token(0, kPage, nic));
    }
  }

  void Revoke() override {
    good_->Revoke();
    for (const auto& [size, registration] : partial_) {
      registration->Revoke();
    }
  }

  std::string Token(uint64_t offset, uint64_t size, size_t nic) override {
    const bool bad = sabotage_.Next();
    sabotage_.Record(buffer_, nic, bad);
    return bad ? BadToken(size, nic) : good_->Token(offset, size, nic);
  }

 private:
  // Names memory that isn't registered, or only its beginning is.
  std::string BadToken(uint64_t claimed_size, size_t nic) {
    const size_t kind = next_kind_++ % (partial_.size() + 1);
    std::string text = revoked_[nic];
    if (kind < partial_.size()) {
      const auto& [size, registration] = partial_[kind];
      text = registration->Token(0, size, nic);
    }
    TokenInfo info;
    DecodeToken(text, info);
    uint8_t gid[16];
    for (int i = 0; i < 16; ++i) {
      sscanf(info.gid.c_str() + 2 * i, "%2hhx", gid + i);
    }
    return FormatToken(info.addr, static_cast<uint32_t>(claimed_size),
                       info.rkey, info.lid, info.dctn, gid);
  }

  static inline std::atomic<size_t> next_kind_{0};

  Sabotage& sabotage_;
  const char* const buffer_;
  std::unique_ptr<RdmaBuffer> good_;
  std::vector<std::pair<uint64_t, std::unique_ptr<RdmaBuffer>>> partial_;
  std::vector<std::string> revoked_;  // by NIC
};

class FaultyRdma : public Rdma {
 public:
  FaultyRdma(Rdma& real, Sabotage& sabotage, size_t payload, size_t nics)
      : real_(real), sabotage_(sabotage), payload_(payload), nics_(nics) {}
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* buf,
                                             uint64_t size) override {
    return std::make_unique<FaultyBuffer>(
        real_, sabotage_, static_cast<char*>(buf), size, payload_, nics_);
  }
  int Mtu(size_t nic) const override { return real_.Mtu(nic); }
  std::string Describe() const override { return "faulty " + real_.Describe(); }

 private:
  Rdma& real_;
  Sabotage& sabotage_;
  const size_t payload_;
  const size_t nics_;
};

// Writes or reads every object once.
class ObjectSource : public Source {
 public:
  ObjectSource(OwnedObjects& owned, Sabotage& sabotage,
               const FaultsSettings& settings)
      : owned_(owned),
        sabotage_(sabotage),
        settings_(settings),
        data_(settings.object_size + 8 * settings.objects) {
    FillRandom(data_.data(), data_.size());
  }

  void Start(const std::string& method) {
    method_ = method;
    next_object_ = 0;
    accepted_ = 0;
  }

  bool Next(Task& task, char* buffer) override {
    const size_t index = next_object_++;
    if (index >= settings_.objects) {
      return false;
    }
    task.req.method = method_;
    task.req.bucket = owned_.bucket();
    task.req.key = owned_.Claim(std::to_string(index));
    task.transfer = method_ == "PUT" ? Transfer::kUpload : Transfer::kDownload;
    task.len = settings_.object_size;
    task.item = index;
    task.attempts = 20;  // enough to get through all the faults
    if (method_ == "PUT") {
      std::memcpy(buffer, Contents(index), task.len);
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response&, char* buffer) override {
    ++accepted_;
    sabotage_.Accepted(buffer);
    if (method_ == "GET" &&
        std::memcmp(buffer, Contents(task.item), task.len) != 0) {
      ++wrong_;
    }
    return FinishAction::kComplete;
  }

  bool AllAccepted() const { return accepted_ == settings_.objects; }
  size_t wrong() const { return wrong_; }

 private:
  const char* Contents(size_t index) const { return &data_[8 * index]; }

  OwnedObjects& owned_;
  Sabotage& sabotage_;
  const FaultsSettings settings_;
  std::vector<char> data_;
  std::string method_;
  std::atomic<size_t> next_object_{0};
  std::atomic<size_t> accepted_{0};
  std::atomic<size_t> wrong_{0};
};

}  // namespace

bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings) {
  const size_t nics = std::max<size_t>(1, target.nics.size());
  Sabotage sabotage;
  FaultyRdma faulty(target.rdma, sabotage, settings.object_size, nics);
  Engine engine(
      target.s3,
      MakeEngineConfig(target, settings.threads, settings.requests_per_thread,
                       settings.object_size),
      &faulty);
  OwnedObjects owned(target.s3, target.parent, "faults");
  ObjectSource source(owned, sabotage, settings);
  bool ok = true;
  try {
    for (const char* method : {"PUT", "GET"}) {
      sabotage.Reset();
      source.Start(method);
      engine.Run(source);
      ok = sabotage.Passed(method, nics) && source.AllAccepted() && ok;
    }
    std::printf("  %s  %zu of %zu objects are wrong\n",
                source.wrong() == 0 ? "ok  " : "FAIL", source.wrong(),
                settings.objects);
    ok = ok && source.wrong() == 0;
  } catch (const Error& e) {
    std::printf("  FAIL  %s\n", e.what());
    ok = false;
  }
  return owned.DeleteAll() && ok;
}

}  // namespace verbs3
