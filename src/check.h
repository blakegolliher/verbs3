// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_CHECK_H_
#define VERBS3_CHECK_H_

#include "options.h"

namespace verbs3 {

// Runs "verbs3 check": proves on every path that object data really moves over
// RDMA, in both directions. Returns the exit code. Throws Error or Interrupted.
int RunCheck(const Options& options);

}  // namespace verbs3

#endif  // VERBS3_CHECK_H_
