// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/locked_memory.h"

#include <linux/capability.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "util.h"

namespace verbs3 {

void SetLockLimit(uint64_t bytes) {
  const rlimit limit = {bytes, bytes};
  if (setrlimit(RLIMIT_MEMLOCK, &limit) != 0) {
    ThrowSystemError(errno, "setrlimit");
  }
}

void DropLockPrivilege() {
  __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct sets[_LINUX_CAPABILITY_U32S_3] = {};
  if (syscall(SYS_capget, &header, sets) != 0) {
    ThrowSystemError(errno, "capget");
  }
  const auto mask = static_cast<uint32_t>(CAP_TO_MASK(CAP_IPC_LOCK));
  sets[CAP_TO_INDEX(CAP_IPC_LOCK)].effective &= ~mask;
  if (syscall(SYS_capset, &header, sets) != 0) {
    ThrowSystemError(errno, "capset");
  }
}

bool TryToLock(const void* memory, size_t size) {
  // Not mlock(), because the sanitizers replace it with nothing.
  return syscall(SYS_mlock, memory, size) == 0;
}

}  // namespace verbs3
