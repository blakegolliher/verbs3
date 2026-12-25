// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes some of the server's RDMA operations fail, and looks whether the engine
// notices every time. One request in five gets a token that claims the whole
// buffer although only a part of it, or nothing, is registered. The server can
// then move only that part. All data is compared byte for byte at the end.
#ifndef VERBS3_TESTS_HARDWARE_FAULTS_H_
#define VERBS3_TESTS_HARDWARE_FAULTS_H_

#include <cstddef>

#include "hardware/hardware_tests.h"
#include "util.h"

namespace verbs3 {

// How much a run moves.
struct FaultsSettings {
  int threads = 4;
  int requests_per_thread = 8;
  size_t objects = 400;
  size_t object_size = 3 * kMib;
};

// Runs the test and prints what it finds. Returns true if everything passed.
// Throws Error if it can't start.
bool RunFaultsTest(const TestTarget& target, const FaultsSettings& settings);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_FAULTS_H_
