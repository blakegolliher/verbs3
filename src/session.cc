// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "session.h"

#include <sched.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "memory_limits.h"
#include "nic.h"
#include "options.h"
#include "plan.h"
#include "rdma.h"
#include "route.h"
#include "s3_config.h"
#include "util.h"

namespace verbs3 {
namespace {

// Keeps this process, and with it the memory that it touches first, on a NUMA
// node. Uses only CPUs that it may already use, because somebody may have
// chosen them, for example with taskset. If none of them belongs to the node,
// nothing changes. All of that is only faster, so a failure doesn't matter.
void BindToNode(int node) {
  cpu_set_t allowed;
  if (sched_getaffinity(/*pid=*/0, sizeof(allowed), &allowed) != 0) {
    return;
  }
  // Such as "0-63,128-191".
  const std::string list = ReadLine("/sys/devices/system/node/node" +
                                    std::to_string(node) + "/cpulist");
  cpu_set_t cpus;
  CPU_ZERO(&cpus);
  for (const std::string& range : Split(list, ',')) {
    const std::vector<std::string> ends = Split(range, '-');
    const std::optional<int> first = ParseInt(ends.front(), 0, CPU_SETSIZE - 1);
    const std::optional<int> last = ParseInt(ends.back(), 0, CPU_SETSIZE - 1);
    if (!first || !last) {
      return;
    }
    for (int cpu = *first; cpu <= *last; ++cpu) {
      CPU_SET(static_cast<size_t>(cpu), &cpus);
    }
  }
  CPU_AND(&cpus, &cpus, &allowed);
  // This fails without any CPU.
  sched_setaffinity(/*pid=*/0, sizeof(cpus), &cpus);
}

// Returns the NUMA node of the NICs, or nothing if they are on several nodes,
// or if that isn't known. There must be at least one NIC.
std::optional<int> CommonNode(const std::vector<Nic>& nics) {
  const std::optional<int> node = nics.front().numa_node;
  const bool is_common =
      std::all_of(nics.begin(), nics.end(),
                  [&node](const Nic& nic) { return nic.numa_node == node; });
  return is_common ? node : std::nullopt;
}

// Returns the number for the user.
std::string TextOf(const std::optional<int>& number) {
  return number ? std::to_string(*number) : "unknown";
}

}  // namespace

Session::Session(const Options& options)
    : s3_(LoadS3Config(options.endpoints, options.profile, options.region)) {
  s3_.insecure = options.insecure;
  s3_.verbose = options.verbose;
  const bool uses_rdma = options.UsesRdma();
  if (uses_rdma) {
    // Before anything else can fail because of it.
    RequireRdmaLibraries();
  }
  try {
    ChooseNics(options);
  } catch (const Error&) {
    if (uses_rdma || !options.nics.empty()) {
      throw;
    }
    // TCP works without them. Only the counters and the NUMA node stay unknown.
    nics_.clear();
  }
  if (!nics_.empty()) {
    // Before any thread starts or a buffer is touched.
    if (const std::optional<int> node = CommonNode(nics_)) {
      BindToNode(*node);
    }
  }
  if (uses_rdma) {
    rdma_ = OpenRdma(nics_, options.rdma_settings);
  }
}

void Session::ChooseNics(const Options& options) {
  const std::vector<Nic> available = RoceNics(options.sysfs);
  if (options.nics.empty()) {
    Routes routes = FollowRoutes(s3_.paths, available, LocalAddressFor);
    nics_ = std::move(routes.nics);
    s3_.paths = std::move(routes.paths);
  } else {
    nics_ = NicsNamed(options.nics, available);
    s3_.paths = PathsThrough(nics_, s3_.paths);
  }
  for (Nic& nic : nics_) {
    nic = WithDetails(nic, options.sysfs);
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

BufferPlan Session::Plan(const Options& options, uint64_t request_size,
                         uint64_t requests) const {
  Job job;
  job.request_size = request_size;
  job.requests = requests;
  job.threads = options.threads;
  job.concurrency = options.concurrency;
  job.registrations = rdma_ ? nics_.size() : 0;
  return PlanBuffers(job, CurrentMemoryLimits());
}

}  // namespace verbs3
