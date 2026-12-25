// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Tests what an ordinary user can't do, also if root runs the test. Every test
// has a process of its own, so nothing has to be changed back.
#ifndef VERBS3_TESTS_SUPPORT_PRIVILEGES_H_
#define VERBS3_TESTS_SUPPORT_PRIVILEGES_H_

namespace verbs3 {

// Gives up a capability of <linux/capability.h>, such as CAP_IPC_LOCK, if this
// thread has it. Throws Error.
void DropPrivilege(int capability);

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_PRIVILEGES_H_
