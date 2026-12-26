// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "numa.h"

#include <sched.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns the NUMA node of the NICs, or nothing if they are on several nodes,
// or if that isn't known.
std::optional<int> CommonNode(const std::vector<Nic>& nics) {
  if (nics.empty()) {
    return std::nullopt;
  }
  const std::optional<int> node = nics.front().numa_node;
  const bool is_common =
      std::all_of(nics.begin(), nics.end(),
                  [&node](const Nic& nic) { return nic.numa_node == node; });
  return is_common ? node : std::nullopt;
}

}  // namespace

void StayCloseTo(const std::vector<Nic>& nics) {
  const std::optional<int> node = CommonNode(nics);
  if (!node) {
    return;
  }
  cpu_set_t allowed;
  if (sched_getaffinity(/*pid=*/0, sizeof(allowed), &allowed) != 0) {
    return;
  }
  // Such as "0-63,128-191".
  const std::string list = ReadLine("/sys/devices/system/node/node" +
                                    std::to_string(*node) + "/cpulist");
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

}  // namespace verbs3
