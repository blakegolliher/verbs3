// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_TESTS_SUPPORT_LOCK_LIMIT_H_
#define VERBS3_TESTS_SUPPORT_LOCK_LIMIT_H_

#include <sys/resource.h>
#include <unistd.h>

#include <cstdint>

#include "support/testing.h"

namespace verbs3 {

// Limits this process as `ulimit -l` does. For root there is no such limit.
inline void LimitLockedMemory(uint64_t bytes) {
  if (geteuid() == 0) {
    EXPECT(seteuid(65534) == 0);
  }
  const rlimit limit = {bytes, bytes};
  EXPECT(setrlimit(RLIMIT_MEMLOCK, &limit) == 0);
}

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_LOCK_LIMIT_H_
