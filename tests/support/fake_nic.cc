// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_nic.h"

#include <algorithm>
#include <cstring>

#include "util.h"

namespace verbs3 {

class FakeRegistration : public RdmaBuffer {
 public:
  FakeRegistration(FakeNic& nic, uint64_t address, uint64_t size)
      : nic_(nic), address_(address), size_(size) {
    const std::lock_guard lock(nic_.mutex_);
    if (size >
        nic_.lock_limit - std::min(nic_.locked_, nic_.lock_limit.load())) {
      throw Error("no more memory can be locked");
    }
    nic_.free_keys_.reserve(nic_.ranges_.size() + nic_.free_keys_.size() + 1);
    if (nic_.free_keys_.empty()) {
      key_ = nic_.next_key_++;
    } else {
      key_ = nic_.free_keys_.back();
      nic_.free_keys_.pop_back();
    }
    nic_.ranges_[key_] = {address_, size_};
    nic_.locked_ += size_;
  }

  ~FakeRegistration() override { End(); }

  void Revoke() override {
    if (nic_.revocations_until_failure >= 0 &&
        nic_.revocations_until_failure-- == 0) {
      nic_.revocations_until_failure = -1;
      throw Error("injected revocation failure");
    }
    End();
  }

  std::string Token(uint64_t offset, uint64_t size, size_t nic) override {
    if (size == 0 || offset + size > size_) {
      throw Error("no token for a range outside of the buffer");
    }
    const uint8_t last = static_cast<uint8_t>(nic + 1);
    const uint8_t gid[16] = {0, 0, 0,    0,    0,   0, 0, 0,
                             0, 0, 0xff, 0xff, 127, 0, 0, last};
    return FormatToken(address_ + offset, static_cast<uint32_t>(size), key_, 0,
                       7, gid);
  }

 private:
  void End() {
    // Holding the mutex waits for a transfer that is under way.
    const std::lock_guard lock(nic_.mutex_);
    if (alive_) {
      alive_ = false;  // somebody else may get the key at once
      nic_.ranges_.erase(key_);
      nic_.locked_ -= size_;
      nic_.free_keys_.push_back(key_);  // has room, so it can't fail
    }
  }

  FakeNic& nic_;
  const uint64_t address_;
  const uint64_t size_;
  uint32_t key_ = 0;
  bool alive_ = true;
};

std::unique_ptr<RdmaBuffer> FakeNic::RegisterBuffer(void* buf, uint64_t size) {
  if (registrations_until_failure >= 0 && registrations_until_failure-- == 0) {
    registrations_until_failure = -1;
    throw Error("injected registration failure");
  }
  return std::make_unique<FakeRegistration>(
      *this, reinterpret_cast<uint64_t>(buf), size);
}

uint64_t FakeNic::Accessible(const TokenInfo& token) const {
  if (unprotected_nic >= 0 &&
      token.gid.ends_with(StrFormat("%02x", unprotected_nic + 1))) {
    return token.size;
  }
  const auto found = ranges_.find(token.rkey);
  if (found == ranges_.end()) {
    return 0;
  }
  const Range& range = found->second;
  if (token.addr < range.address || token.addr >= range.address + range.size) {
    return 0;
  }
  return std::min<uint64_t>(token.size,
                            range.address + range.size - token.addr);
}

uint64_t FakeNic::Write(const TokenInfo& token, std::string_view data) {
  const std::lock_guard lock(mutex_);
  const uint64_t size = std::min<uint64_t>(Accessible(token), data.size());
  if (size > 0) {
    std::memcpy(reinterpret_cast<void*>(token.addr), data.data(), size);
  }
  return size;
}

std::string FakeNic::Read(const TokenInfo& token) {
  const std::lock_guard lock(mutex_);
  return std::string(reinterpret_cast<const char*>(token.addr),
                     Accessible(token));
}

size_t FakeNic::live_registrations() const {
  const std::lock_guard lock(mutex_);
  return ranges_.size();
}

}  // namespace verbs3
