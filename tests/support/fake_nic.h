// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// An RDMA NIC for tests without hardware. It keeps a table of registered memory
// in this process, and FakeStore moves data through it like a real server does.
// It can stand for several NICs: in the tokens, their addresses are 127.0.0.1,
// 127.0.0.2 and so on.
// It says nothing about the behavior or the ordering of real hardware.
#ifndef VERBS3_TESTS_SUPPORT_FAKE_NIC_H_
#define VERBS3_TESTS_SUPPORT_FAKE_NIC_H_

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "protocol.h"
#include "rdma.h"

namespace verbs3 {

class FakeNic : public Rdma {
 public:
  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* buf, uint64_t size) override;
  int Mtu(size_t) const override { return 4096; }
  std::string Describe() const override { return "fake NIC"; }

  // The server's side. Moves what lies within the registration that the token
  // names, and returns how many bytes that were: 0 after a revocation.
  uint64_t Write(const TokenInfo& token, std::string_view data);
  std::string Read(const TokenInfo& token);

  size_t live_registrations() const;

  // The next registrations succeed until this many are done. -1: always.
  std::atomic<int> registrations_until_failure{-1};
  // The same for ending the access. A registration that can't be ended stays.
  std::atomic<int> revocations_until_failure{-1};
  // How much memory can be registered at the same time, like with `ulimit -l`.
  std::atomic<uint64_t> lock_limit{UINT64_MAX};
  // Through this NIC, the server can use any address, whatever is registered.
  // -1: none.
  std::atomic<int> unprotected_nic{-1};

 private:
  friend class FakeRegistration;
  struct Range {
    uint64_t address;
    uint64_t size;
  };
  // The part of the token's range that is registered. Takes the held mutex.
  uint64_t Accessible(const TokenInfo& token) const;

  mutable std::mutex mutex_;
  std::map<uint32_t, Range> ranges_;  // by remote key
  std::vector<uint32_t> free_keys_;   // given out again, like real NICs do
  uint32_t next_key_ = 0x100;
  uint64_t locked_ = 0;  // bytes in ranges_
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_NIC_H_
