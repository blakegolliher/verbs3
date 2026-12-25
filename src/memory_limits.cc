// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Nothing else belongs into this file: a test that defines
// CurrentMemoryLimits() itself is linked without it.
#include "memory_limits.h"

#include <sys/resource.h>
#include <unistd.h>

#include <fstream>
#include <string>

namespace verbs3 {
namespace {

uint64_t AvailableMemory() {
  std::ifstream f("/proc/meminfo");
  std::string name;
  uint64_t kb = 0;
  while (f >> name >> kb && name != "MemAvailable:") {
    f.ignore(100, '\n');
  }
  return kb * 1024;
}

uint64_t LockableMemory() {
  rlimit rl{};
  getrlimit(RLIMIT_MEMLOCK, &rl);
  return geteuid() == 0 || rl.rlim_cur == RLIM_INFINITY ? UINT64_MAX
                                                        : rl.rlim_cur;
}

}  // namespace

MemoryLimits CurrentMemoryLimits() {
  return {AvailableMemory(), LockableMemory()};
}

}  // namespace verbs3
