// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// One RDMA NIC, and what verbs3 has it do.
#ifndef VERBS3_RDMA_DEVICE_H_
#define VERBS3_RDMA_DEVICE_H_

#include <infiniband/verbs.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "nic.h"
#include "rdma.h"
#include "util.h"
#include "verbs_loader.h"

namespace verbs3 {

// Releases an object of the library with the function that this member of
// VerbsFunctions points to. The result is ignored, as nothing could be done
// about it.
template <auto VerbsFunctions::* kRelease>
struct Releaser {
  template <typename T>
  void operator()(T* object) const noexcept {
    (Verbs().*kRelease)(object);
  }
};
template <typename T, auto VerbsFunctions::* kRelease>
using Owned = std::unique_ptr<T, Releaser<kRelease>>;

using Context = Owned<ibv_context, &VerbsFunctions::close_device>;
using Domain = Owned<ibv_pd, &VerbsFunctions::dealloc_pd>;
using CompletionQueue = Owned<ibv_cq, &VerbsFunctions::destroy_cq>;
using ReceiveQueue = Owned<ibv_srq, &VerbsFunctions::destroy_srq>;
using QueuePair = Owned<ibv_qp, &VerbsFunctions::destroy_qp>;
using Region = Owned<ibv_mr, &VerbsFunctions::dereg_mr>;

// Returns the error for a call that failed. `error` is 0 if the reason isn't
// known.
Error NicError(const Nic& nic, const std::string& what, int error = 0);

// A NIC with a DC target that is ready.
class RdmaDevice {
 public:
  // Throws Error.
  RdmaDevice(const Nic& nic, const RdmaSettings& settings);
  RdmaDevice(RdmaDevice&&) = default;
  RdmaDevice& operator=(RdmaDevice&&) = default;

  const Nic& nic() const { return nic_; }
  int traffic_class() const { return traffic_class_; }
  int mtu() const { return mtu_; }

  // Lets the server read and write this memory. Throws Error.
  Region Register(void* data, uint64_t size) const;
  // Returns the token for a part of the memory in the region.
  std::string TokenFor(const ibv_mr& region, uint64_t address,
                       uint32_t size) const;

 private:
  Nic nic_;
  int traffic_class_ = 0;
  // In bytes.
  int mtu_ = 0;
  uint16_t lid_ = 0;
  std::array<uint8_t, 16> gid_{};
  // Each of these uses earlier ones, and they are released in reverse order.
  Context context_;
  Domain domain_;
  CompletionQueue completion_queue_;
  ReceiveQueue receive_queue_;
  QueuePair target_;
};

}  // namespace verbs3

#endif  // VERBS3_RDMA_DEVICE_H_
