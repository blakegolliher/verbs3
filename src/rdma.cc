// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA side of the client. It is passive: every NIC gets a DC target,
// through which the server reads and writes the registered memory by itself.
// Nothing is sent, received or polled for here.
#include "rdma.h"

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"
#include "protocol.h"
#include "rdma_device.h"
#include "util.h"
#include "verbs_loader.h"

namespace verbs3 {
namespace {

// Memory that is registered with every NIC.
class VerbsBuffer : public RdmaBuffer {
 public:
  // The devices must outlive this. Throws Error.
  VerbsBuffer(const std::vector<RdmaDevice>* devices, void* data, uint64_t size)
      : devices_(*devices),
        address_(reinterpret_cast<uintptr_t>(data)),
        size_(size) {
    for (const RdmaDevice& device : devices_) {
      regions_.push_back(device.Register(data, size));
    }
  }
  VerbsBuffer(const VerbsBuffer&) = delete;
  VerbsBuffer& operator=(const VerbsBuffer&) = delete;

  std::string Token(uint64_t offset, uint64_t size,
                    size_t nic_index) const override {
    const bool is_inside = offset <= size_ && size <= size_ - offset;
    if (nic_index >= regions_.size() || size == 0 || size > kMaxTokenBytes ||
        !is_inside) {
      throw Error(StrFormat("no RDMA token for %" PRIu64 " bytes at %" PRIu64
                            " of a %" PRIu64 " byte buffer through NIC %zu",
                            size, offset, size_, nic_index));
    }
    return devices_[nic_index].TokenFor(*regions_[nic_index], address_ + offset,
                                        static_cast<uint32_t>(size));
  }

  void Revoke() override {
    while (!regions_.empty()) {
      const int error = Verbs().dereg_mr(regions_.back().get());
      if (error != 0) {
        throw NicError(devices_[regions_.size() - 1].nic(),
                       "could not end the access to a buffer", error);
      }
      // It doesn't exist any more, so nothing may release it again.
      static_cast<void>(regions_.back().release());
      regions_.pop_back();
    }
  }

 private:
  const std::vector<RdmaDevice>& devices_;
  const uint64_t address_;
  const uint64_t size_;
  // One for each device, or fewer after Revoke().
  std::vector<Region> regions_;
};

// The NICs behind the RDMA libraries.
class VerbsRdma : public Rdma {
 public:
  // Throws Error.
  VerbsRdma(const std::vector<Nic>& nics, const RdmaSettings& settings)
      : settings_(settings) {
    for (const Nic& nic : nics) {
      devices_.emplace_back(nic, settings);
    }
  }
  VerbsRdma(const VerbsRdma&) = delete;
  VerbsRdma& operator=(const VerbsRdma&) = delete;

  std::unique_ptr<RdmaBuffer> RegisterBuffer(void* data,
                                             uint64_t size) override {
    return std::make_unique<VerbsBuffer>(&devices_, data, size);
  }

  int Mtu(size_t nic_index) const override { return devices_[nic_index].mtu(); }

  std::string Describe() const override {
    std::string text;
    for (const RdmaDevice& device : devices_) {
      const int traffic_class = device.traffic_class();
      text += text.empty() ? "" : ", ";
      text += StrFormat("%s traffic class %d (DSCP %d%s)",
                        device.nic().ibdev.c_str(), traffic_class,
                        traffic_class / 4, OriginOf(device).c_str());
    }
    if (settings_.dc_key != kDefaultDcKey) {
      text += StrFormat(", DC key 0x%x", settings_.dc_key);
    }
    return text;
  }

 private:
  // Returns where the traffic class of the NIC comes from.
  std::string OriginOf(const RdmaDevice& device) const {
    const std::optional<int>& wanted = settings_.traffic_class;
    if (device.nic().traffic_class) {
      return wanted && *wanted != device.traffic_class()
                 ? StrFormat(
                       ", set by the system, so --traffic-class %d has no "
                       "effect",
                       *wanted)
                 : ", set by the system";
    }
    if (device.nic().has_unclear_traffic_class) {
      return ", but the system sets one that isn't clear";
    }
    return wanted ? "" : ", the system sets none";
  }

  const RdmaSettings settings_;
  std::vector<RdmaDevice> devices_;
};

}  // namespace

void RequireRdmaLibraries() { Verbs(); }

std::unique_ptr<Rdma> OpenRdma(const std::vector<Nic>& nics,
                               const RdmaSettings& settings) {
  return std::make_unique<VerbsRdma>(nics, settings);
}

}  // namespace verbs3
