// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/locked_memory.h"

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

bool TryToLock(const void* memory, size_t size) {
  // Not mlock(), because the sanitizers replace it with nothing.
  return syscall(SYS_mlock, memory, size) == 0;
}

}  // namespace verbs3
