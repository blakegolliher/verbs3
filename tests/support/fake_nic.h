// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// An RDMA NIC for tests without hardware. It keeps a table of registered memory
// in this process, and FakeStore moves data through it like a real server does.
// It stands for two NICs. In the tokens, their addresses are 127.0.0.1 and
// 127.0.0.2.
//
// It says nothing about the behavior or the ordering of real hardware.
#ifndef VERBS3_TESTS_SUPPORT_FAKE_NIC_H_
#define VERBS3_TESTS_SUPPORT_FAKE_NIC_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "protocol.h"
#include "rdma.h"

namespace verbs3 {

// Any thread can call the functions.
class FakeNic : public Rdma {
 public:
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                             uint64_t size) override;
  int Mtu(size_t /*nic*/) const override { return 4096; }
  std::string Describe() const override { return "fake NIC"; }

  // ---- The server's side ----

  // Both move what lies within the registration that the token names, which is
  // nothing after a revocation. Returns how many bytes that were.
  uint64_t Write(const TokenInfo& token, std::string_view data);
  std::string Read(const TokenInfo& token);

  // ---- For tests ----

  size_t live_registrations() const;

  // The next registrations succeed until this many are done. -1 means that all
  // do.
  void set_registrations_until_failure(int count) {
    registrations_until_failure_ = count;
  }
  // The same for ending the access. A registration that can't be ended stays.
  void set_revocations_until_failure(int count) {
    revocations_until_failure_ = count;
  }
  // Returns -1 again after the failure.
  int revocations_until_failure() const { return revocations_until_failure_; }
  // How much memory can be registered at the same time, like with `ulimit -l`.
  void set_lock_limit(uint64_t bytes) { lock_limit_ = bytes; }
  // Through this NIC, the server can use any address, whatever is registered.
  void set_unprotected_nic(size_t nic_index) {
    unprotected_nic_ = static_cast<int>(nic_index);
  }

 private:
  class Registration;
  // Memory that is registered.
  struct Range {
    uint64_t address = 0;
    uint64_t size = 0;
  };

  // Returns how much of the token's range is registered. The caller must hold
  // the mutex.
  uint64_t Accessible(const TokenInfo& token) const;

  std::atomic<int> registrations_until_failure_{-1};
  std::atomic<int> revocations_until_failure_{-1};
  std::atomic<uint64_t> lock_limit_{UINT64_MAX};
  // -1 if there is none.
  std::atomic<int> unprotected_nic_{-1};

  // Guards everything below.
  mutable std::mutex mutex_;
  // By remote key.
  std::map<uint32_t, Range> ranges_;
  // Of registrations that ended. They are given out again, like real NICs do.
  std::vector<uint32_t> free_keys_;
  uint32_t next_key_ = 0x100;
  // The bytes in ranges_.
  uint64_t locked_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_NIC_H_
