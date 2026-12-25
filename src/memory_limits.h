// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How much memory the buffers may take.
#ifndef VERBS3_MEMORY_LIMITS_H_
#define VERBS3_MEMORY_LIMITS_H_

#include <cstdint>

namespace verbs3 {

struct MemoryLimits {
  uint64_t available = 0;  // bytes that programs can still get
  uint64_t lockable = 0;   // bytes, UINT64_MAX if there is no limit
};

// Of this process, now. Tests that must not depend on the machine have a
// version of their own.
MemoryLimits CurrentMemoryLimits();

}  // namespace verbs3

#endif  // VERBS3_MEMORY_LIMITS_H_
