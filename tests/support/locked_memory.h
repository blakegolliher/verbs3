// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Changes what this process may lock, and finds out what it really can. Every
// test has a process of its own, so nothing has to be changed back.
#ifndef VERBS3_TESTS_SUPPORT_LOCKED_MEMORY_H_
#define VERBS3_TESTS_SUPPORT_LOCKED_MEMORY_H_

#include <cstddef>
#include <cstdint>

namespace verbs3 {

// Does what `ulimit -l` does. Throws Error.
void SetLockLimit(uint64_t bytes);

// Gives up the privilege to lock more than the limit. Throws Error.
void DropLockPrivilege();

// Locks this memory, and returns whether the kernel allowed that.
bool TryToLock(const void* memory, size_t size);

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_LOCKED_MEMORY_H_
