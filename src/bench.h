// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_BENCH_H_
#define VERBS3_BENCH_H_

#include "options.h"

namespace verbs3 {

// Runs "verbs3 bench": measures transfers from memory to memory, without a
// disk. Returns the exit code. Throws Error or Interrupted.
int RunBench(const Options& options);

}  // namespace verbs3

#endif  // VERBS3_BENCH_H_
