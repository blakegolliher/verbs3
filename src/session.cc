// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "session.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "memory_limits.h"
#include "nic.h"
#include "numa.h"
#include "options.h"
#include "plan.h"
#include "rdma.h"
#include "route.h"
#include "s3_config.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns the number for the user.
std::string TextOf(const std::optional<int>& number) {
  return number ? std::to_string(*number) : "unknown";
}

}  // namespace

Session::Session(const Options& options)
    : options_(options),
      s3_(LoadS3Config(options.endpoints, options.profile, options.region)) {
  s3_.insecure = options.insecure;
  s3_.verbosity = options.verbosity;
  if (options.UsesRdma()) {
    RequireRdmaLibraries();
  }
  ChooseNicsIfPossible();
  StayCloseTo(nics_);
  if (options.UsesRdma()) {
    rdma_ = OpenRdma(nics_, options.rdma_settings);
  }
}

void Session::ChooseNicsIfPossible() {
  try {
    ChooseNics();
  } catch (const Error&) {
    if (options_.UsesRdma() || !options_.nics.empty()) {
      throw;
    }
    // TCP works without them. Only the counters and the NUMA node stay unknown.
  }
}

void Session::ChooseNics() {
  const std::vector<Nic> available = RoceNics(options_.sysfs);
  if (options_.nics.empty()) {
    Routes routes = FollowRoutes(s3_.paths, available, LocalAddressFor);
    nics_ = std::move(routes.nics);
    s3_.paths = std::move(routes.paths);
  } else {
    nics_ = NicsNamed(options_.nics, available);
    s3_.paths = PathsThrough(nics_, s3_.paths);
  }
  for (Nic& nic : nics_) {
    nic = WithDetails(nic, options_.sysfs);
  }
}

std::string Session::About() const {
  std::string text;
  for (size_t i = 0; i < nics_.size(); ++i) {
    const Nic& nic = nics_[i];
    text += StrFormat("NIC: %s port %d (%s, %s), %s, ", nic.ibdev.c_str(),
                      nic.port, nic.netdev.c_str(), nic.ipv4.c_str(),
                      nic.rate.empty() ? "unknown rate" : nic.rate.c_str());
    if (rdma_) {
      text += StrFormat("RDMA MTU %d, ", rdma_->Mtu(i));
    }
    text += "Ethernet MTU " + TextOf(nic.ethernet_mtu) + ", GID index " +
            std::to_string(nic.gid_index) + ", NUMA node " +
            TextOf(nic.numa_node) + "\n";
  }
  if (rdma_) {
    text += "RDMA: " + rdma_->Describe() + "\n";
  }
  return text;
}

BufferPlan Session::Plan(uint64_t request_size, uint64_t requests) const {
  BufferDemand demand;
  demand.request_size = request_size;
  demand.requests = requests;
  demand.threads = options_.threads;
  demand.concurrency = options_.concurrency;
  demand.registrations = rdma_ ? nics_.size() : 0;
  return PlanBuffers(demand, CurrentMemoryLimits());
}

}  // namespace verbs3
