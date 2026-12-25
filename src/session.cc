// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "session.h"

#include <sched.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "route.h"
#include "util.h"

namespace verbs3 {

// Keeps this process, and with it the memory that it touches first, on the NUMA
// node of the NIC. That is only faster, so a failure doesn't matter.
static void BindToNode(int node) {
  // Such as "0-63,128-191"
  const std::string list = ReadLine("/sys/devices/system/node/node" +
                                    std::to_string(node) + "/cpulist");
  cpu_set_t set;
  CPU_ZERO(&set);
  for (const char* p = list.c_str(); *p;) {
    char* end = nullptr;
    const unsigned long first = strtoul(p, &end, 10);
    const unsigned long last = *end == '-' ? strtoul(end + 1, &end, 10) : first;
    for (unsigned long cpu = first; cpu <= last && cpu < CPU_SETSIZE; cpu++) {
      CPU_SET(cpu, &set);
    }
    p = *end == ',' ? end + 1 : end + strlen(end);
  }
  if (CPU_COUNT(&set)) {
    sched_setaffinity(0, sizeof(set), &set);
  }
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
    if (std::all_of(nics.begin(), nics.end(),
                    [&](const Nic& n) { return n.numa == nics[0].numa; })) {
      BindToNode(nics[0].numa);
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
  for (const Nic& n : nics) {
    s += StrFormat(
        "NIC: %s port %d (%s, %s), %s, RDMA MTU %d, Ethernet MTU %d, GID index "
        "%d, NUMA node %d\n",
        n.ibdev.c_str(), n.port, n.netdev.c_str(), n.ipv4.c_str(),
        n.rate.c_str(), n.active_mtu, n.net_mtu, n.gid_index, n.numa);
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
