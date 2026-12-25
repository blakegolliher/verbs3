// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "session.h"

#include <sched.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "route.h"
#include "util.h"

namespace verbs3 {

// Keeps this process, and with it the memory that it touches first, on the NUMA
// node of the NIC. That is only faster, so a failure doesn't matter.
static void BindToNode(int node) {
  // Such as "0-63,128-191"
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
  sched_setaffinity(0, sizeof(cpus), &cpus);
}

static std::string TextOf(const std::optional<int>& number) {
  return number ? std::to_string(*number) : "unknown";
}

void Session::ChooseNics(const Options& opt) {
  const std::vector<Nic> available = RoceNics(opt.sysfs);
  if (opt.nics.empty()) {
    nics = FollowRoutes(s3.paths, available, LocalAddressFor);
  } else {
    nics = NicsNamed(opt.nics, available);
    s3.paths = PathsThrough(nics, s3.paths);
  }
  for (Nic& n : nics) {
    ReadDetails(n, opt.sysfs);
  }
}

Session::Session(const Options& opt)
    : s3(LoadS3Config(opt.endpoint, opt.profile, opt.region)) {
  s3.insecure = opt.insecure;
  s3.verbose = opt.verbose;
  const bool use_rdma = opt.UsesRdma();
  if (use_rdma) {
    RequireRdmaLibraries();  // before anything else can fail because of it
  }
  try {
    ChooseNics(opt);
    // Before any thread starts or buffer is touched
    const std::optional<int> node = nics[0].numa_node;
    if (node && std::all_of(nics.begin(), nics.end(), [&](const Nic& nic) {
          return nic.numa_node == node;
        })) {
      BindToNode(*node);
    }
  } catch (const Error&) {
    if (use_rdma || !opt.nics.empty()) {
      throw;
    }
    nics.clear();
  }
  if (use_rdma) {
    rdma = OpenRdma(nics, opt.rdma_settings);
  }
}

std::string Session::About() const {
  std::string s;
  for (size_t i = 0; i < nics.size(); ++i) {
    const Nic& nic = nics[i];
    s += StrFormat("NIC: %s port %d (%s, %s), %s, ", nic.ibdev.c_str(),
                   nic.port, nic.netdev.c_str(), nic.ipv4.c_str(),
                   nic.rate.empty() ? "unknown rate" : nic.rate.c_str());
    if (rdma) {
      s += StrFormat("RDMA MTU %d, ", rdma->Mtu(i));
    }
    s += "Ethernet MTU " + TextOf(nic.ethernet_mtu) + ", GID index " +
         std::to_string(nic.gid_index) + ", NUMA node " +
         TextOf(nic.numa_node) + "\n";
  }
  return rdma ? s + "RDMA: " + rdma->Describe() + "\n" : s;
}

BufferPlan Session::Plan(const Options& opt, uint64_t request_size,
                         uint64_t requests) const {
  return PlanBuffers({request_size, requests, opt.threads, opt.concurrency,
                      rdma ? nics.size() : 0},
                     CurrentMemoryLimits());
}

}  // namespace verbs3
