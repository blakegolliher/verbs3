// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_nic.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "nic.h"
#include "protocol.h"
#include "rdma.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kNicCount = 2;

// Counts down to a failure. Returns true if it is time for it. Then the number
// is -1, which means that there is no other failure. If several threads call
// this at the same time, only one of them gets true.
bool IsTimeToFail(std::atomic<int>& remaining) {
  int count = remaining;
  while (count >= 0 && !remaining.compare_exchange_weak(count, count - 1)) {
  }
  return count == 0;
}

// Returns the IPv4 address of the NIC with this index.
std::string AddressOfNic(size_t nic_index) {
  return "127.0.0." + std::to_string(nic_index + 1);
}

}  // namespace

class FakeNic::Registration : public RdmaBuffer {
 public:
  // The NIC must outlive this. Throws Error.
  Registration(FakeNic* nic, uint64_t address, uint64_t size);
  Registration(const Registration&) = delete;
  Registration& operator=(const Registration&) = delete;
  ~Registration() override { End(); }

  void Revoke() override;
  std::string Token(uint64_t offset, uint64_t size,
                    size_t nic_index) const override;

 private:
  // Ends the access, if that didn't happen yet.
  void End();

  FakeNic& nic_;
  const uint64_t address_;
  const uint64_t size_;
  uint32_t key_ = 0;
  // Guarded by the mutex of the NIC.
  bool is_alive_ = true;
};

FakeNic::Registration::Registration(FakeNic* nic, uint64_t address,
                                    uint64_t size)
    : nic_(*nic), address_(address), size_(size) {
  const std::lock_guard lock(nic_.mutex_);
  const uint64_t limit = nic_.lock_limit_;
  if (size > limit - std::min(nic_.locked_, limit)) {
    throw Error("no more memory can be locked");
  }
  // So that End() can't fail.
  nic_.free_keys_.reserve(nic_.ranges_.size() + nic_.free_keys_.size() + 1);
  if (nic_.free_keys_.empty()) {
    key_ = nic_.next_key_++;
  } else {
    key_ = nic_.free_keys_.back();
    nic_.free_keys_.pop_back();
  }
  nic_.ranges_[key_] = {.address = address_, .size = size_};
  nic_.locked_ += size_;
}

void FakeNic::Registration::Revoke() {
  if (IsTimeToFail(nic_.revocations_until_failure_)) {
    throw Error("injected revocation failure");
  }
  End();
}

std::string FakeNic::Registration::Token(uint64_t offset, uint64_t size,
                                         size_t nic_index) const {
  if (size == 0 || size > size_ || offset > size_ - size ||
      nic_index >= kNicCount) {
    throw Error("no token for such a range or NIC");
  }
  {
    // The key of a revoked buffer can belong to another one by now.
    const std::lock_guard lock(nic_.mutex_);
    if (!is_alive_) {
      throw Error("no token for a revoked buffer");
    }
  }
  TokenInfo token;
  token.address = address_ + offset;
  token.size = static_cast<uint32_t>(size);
  token.rkey = key_;
  token.dct_number = 7;
  token.gid = GidOf(AddressOfNic(nic_index));
  return FormatToken(token);
}

void FakeNic::Registration::End() {
  // Holding the mutex waits for a transfer that is under way.
  const std::lock_guard lock(nic_.mutex_);
  if (!is_alive_) {
    return;
  }
  is_alive_ = false;
  nic_.ranges_.erase(key_);
  nic_.locked_ -= size_;
  // Somebody else may get the key at once.
  nic_.free_keys_.push_back(key_);
}

std::unique_ptr<RdmaBuffer> FakeNic::RegisterBuffer(void* data, uint64_t size) {
  if (IsTimeToFail(registrations_until_failure_)) {
    throw Error("injected registration failure");
  }
  return std::make_unique<Registration>(this, reinterpret_cast<uint64_t>(data),
                                        size);
}

uint64_t FakeNic::Accessible(const TokenInfo& token) const {
  const int unprotected = unprotected_nic_;
  if (unprotected >= 0 &&
      token.gid == GidOf(AddressOfNic(static_cast<size_t>(unprotected)))) {
    return token.size;
  }
  const auto found = ranges_.find(token.rkey);
  if (found == ranges_.end()) {
    return 0;
  }
  const uint64_t begin = found->second.address;
  const uint64_t end = begin + found->second.size;
  if (token.address < begin || token.address >= end) {
    return 0;
  }
  return std::min<uint64_t>(token.size, end - token.address);
}

uint64_t FakeNic::Write(const TokenInfo& token, std::string_view data) {
  const std::lock_guard lock(mutex_);
  const uint64_t size = std::min<uint64_t>(Accessible(token), data.size());
  if (size > 0) {
    // A real token has the address as a number, too.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    std::memcpy(reinterpret_cast<void*>(token.address), data.data(), size);
  }
  return size;
}

std::string FakeNic::Read(const TokenInfo& token) {
  const std::lock_guard lock(mutex_);
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  return {reinterpret_cast<const char*>(token.address), Accessible(token)};
}

size_t FakeNic::live_registrations() const {
  const std::lock_guard lock(mutex_);
  return ranges_.size();
}

}  // namespace verbs3
