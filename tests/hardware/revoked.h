// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What happens when the server uses a token after its buffer was deregistered?
// That is what a server does that is still busy with a request we gave up on.
// The memory must stay untouched, and other requests on the same NIC must go on
// working.
//
// Deregistering alone doesn't achieve that: registering the same memory again
// usually gets the same key, and then the old token is valid again. So the
// engine moves to a new address, registers that first, and never uses the old
// address again. This test does the same.
#ifndef VERBS3_TESTS_HARDWARE_REVOKED_H_
#define VERBS3_TESTS_HARDWARE_REVOKED_H_

#include "hardware/hardware_tests.h"

namespace verbs3 {

// Runs the test through every NIC and prints what it finds. Returns true if
// everything passed. Throws Error if it can't start.
bool RunRevokedTest(const TestTarget& target);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_REVOKED_H_
