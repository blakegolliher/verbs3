// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The client side of S3 over RDMA: register memory and describe it to the
// server in a token.
#ifndef VERBS3_RDMA_H_
#define VERBS3_RDMA_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nic.h"
#include "protocol.h"

namespace verbs3 {

struct RdmaSettings {
  int traffic_class = -1;  // only used if the system sets none; -1: 0
  uint32_t dc_key = kDefaultDcKey;
};

// A memory range that the server can read and write. The access ends with
// Revoke(), or at the latest in the destructor.
class RdmaBuffer {
 public:
  virtual ~RdmaBuffer() = default;
  // Throws Error if the NIC didn't confirm that the access ended. The
  // destructor can't tell.
  virtual void Revoke() = 0;
  // Describe `size` bytes at `offset`, to be reached through the given NIC. Can
  // be called from any thread.
  virtual std::string Token(uint64_t offset, uint64_t size, size_t nic) = 0;
};

class Rdma {
 public:
  virtual ~Rdma() = default;
  // on every NIC
  virtual std::unique_ptr<RdmaBuffer> RegisterBuffer(void* buf,
                                                     uint64_t size) = 0;
  // Returns the RDMA MTU of this NIC's port in bytes.
  virtual int Mtu(size_t nic) const = 0;
  virtual std::string Describe() const = 0;
};

// throws Error
std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& nics,
                               const RdmaSettings& settings);
void RequireRdmaLibraries();  // throws Error that says which package to install

}  // namespace verbs3

#endif  // VERBS3_RDMA_H_
