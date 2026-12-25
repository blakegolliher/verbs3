// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Nothing else belongs in this file: a test that defines CurrentMemoryLimits()
// itself is linked without it.
#include "memory_limits.h"

#include <linux/capability.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <fstream>
#include <istream>
#include <optional>
#include <sstream>
#include <string>

#include "util.h"

namespace verbs3 {
namespace {

// Returns the bytes that programs can still get. Throws Error.
uint64_t AvailableMemory() {
  std::ifstream meminfo("/proc/meminfo");
  const std::optional<uint64_t> bytes = ParseAvailableMemory(meminfo);
  if (!bytes) {
    throw Error(
        "/proc/meminfo doesn't say how much memory is available, so it isn't "
        "clear how many buffers are possible");
  }
  return *bytes;
}

// Returns true if this process may lock memory without a limit, as far as its
// user namespace is concerned. Throws Error.
bool HasLockCapability() {
  __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct sets[_LINUX_CAPABILITY_U32S_3] = {};
  if (syscall(SYS_capget, &header, sets) != 0) {
    const int error = errno;
    ThrowSystemError(error, "cannot read the capabilities of this process");
  }
  return (sets[CAP_TO_INDEX(CAP_IPC_LOCK)].effective &
          CAP_TO_MASK(CAP_IPC_LOCK)) != 0;
}

// Returns true if this process is in the user namespace that the system started
// with. Only that one maps every user ID to itself.
bool IsInFirstUserNamespace() {
  std::ifstream map("/proc/self/uid_map");
  if (!map) {
    return true;  // This kernel has no user namespaces.
  }
  uint64_t inside = 0;
  uint64_t outside = 0;
  uint64_t count = 0;
  map >> inside >> outside >> count;
  return inside == 0 && outside == 0 && count == UINT32_MAX;
}

// Returns the bytes that this process may lock, or UINT64_MAX if there is no
// limit. Throws Error.
uint64_t LockableMemory() {
  // This is what the kernel looks at, and not the user ID: root in a container
  // often lacks the capability, and one that a user namespace gives doesn't
  // count here.
  if (HasLockCapability() && IsInFirstUserNamespace()) {
    return UINT64_MAX;
  }
  rlimit limit = {};
  if (getrlimit(RLIMIT_MEMLOCK, &limit) != 0) {
    const int error = errno;
    ThrowSystemError(error, "cannot read the limit for locked memory");
  }
  return limit.rlim_cur == RLIM_INFINITY ? UINT64_MAX : limit.rlim_cur;
}

}  // namespace

MemoryLimits CurrentMemoryLimits() {
  return {AvailableMemory(), LockableMemory()};
}

std::optional<uint64_t> ParseAvailableMemory(std::istream& meminfo) {
  constexpr uint64_t kKib = 1024;
  std::string line;
  while (std::getline(meminfo, line)) {
    std::istringstream fields(line);
    std::string name;
    std::string number;
    std::string unit;
    fields >> name >> number >> unit;
    if (name != "MemAvailable:") {
      continue;
    }
    const std::optional<uint64_t> kib = ParseByteCount(number);
    if (!kib || unit != "kB" || *kib > UINT64_MAX / kKib) {
      return std::nullopt;
    }
    return *kib * kKib;
  }
  return std::nullopt;
}

}  // namespace verbs3
