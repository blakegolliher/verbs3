// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Mixed uploads and downloads for a long time, with every byte verified.
// Every slot owns some objects. It keeps overwriting them with new contents and
// reads random ranges back, so stale, misplaced and missing data are noticed.
#ifndef VERBS3_TESTS_HARDWARE_SOAK_H_
#define VERBS3_TESTS_HARDWARE_SOAK_H_

#include <cstddef>

#include "hardware/hardware_tests.h"

namespace verbs3 {

struct SoakSettings {
  double seconds = 0;
  int threads = 8;
  int requests_per_thread = 16;
  size_t largest_object = size_t{16} << 20;
};

// Prints what it does and returns whether everything passed.
bool RunSoakTest(const TestTarget& target, const SoakSettings& settings);

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_SOAK_H_
