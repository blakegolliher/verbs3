// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The client side of S3 over RDMA: it registers memory, and describes it to the
// server in a token. The rest is passive. Every NIC gets a DC target, through
// which the server reads and writes that memory by itself. Nothing is sent,
// received or polled for here.
#ifndef VERBS3_RDMA_H_
#define VERBS3_RDMA_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"
#include "protocol.h"

namespace verbs3 {

// What the user can choose for the DC targets.
struct RdmaSettings {
  // Only used if the system sets none. Nothing means that nobody chose one, and
  // is the same as 0.
  std::optional<int> traffic_class;
  uint32_t dc_key = kDefaultDcKey;
};

// A memory range that the server can read and write. The access ends with
// Revoke(), or at the latest in the destructor.
class RdmaBuffer {
 public:
  RdmaBuffer(const RdmaBuffer&) = delete;
  RdmaBuffer& operator=(const RdmaBuffer&) = delete;
  virtual ~RdmaBuffer() = default;
  // Ends the access. Throws Error if the NIC didn't confirm that. The
  // destructor can't tell.
  virtual void Revoke() = 0;
  // Returns the token for `size` bytes at `offset`, to be reached through the
  // NIC with this index. Any thread can call it. Throws Error if there is no
  // such NIC, or if these bytes aren't in the buffer.
  virtual std::string Token(uint64_t offset, uint64_t size,
                            size_t nic_index) const = 0;

 protected:
  RdmaBuffer() = default;
};

// Several NICs, each ready to serve RDMA requests. Their indexes are those in
// the list that OpenRdma() got. Any thread can call the functions.
class Rdma {
 public:
  Rdma(const Rdma&) = delete;
  Rdma& operator=(const Rdma&) = delete;
  virtual ~Rdma() = default;
  // Registers the memory with every NIC. It must stay there for as long as the
  // result exists, and this for longer than that. Throws Error.
  virtual std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                                     uint64_t size) = 0;
  // Returns the RDMA MTU of a NIC's port in bytes. There must be such a NIC.
  virtual int Mtu(size_t nic_index) const = 0;
  // Returns the settings of all NICs, for the user.
  virtual std::string Describe() const = 0;

 protected:
  Rdma() = default;
};

// Opens the NICs and gives each of them a DC target. Throws Error.
std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& nics,
                               const RdmaSettings& settings);

// Throws Error that says which package to install if the RDMA libraries are
// missing.
void RequireRdmaLibraries();

}  // namespace verbs3

#endif  // VERBS3_RDMA_H_
