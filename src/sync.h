// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_SYNC_H_
#define VERBS3_SYNC_H_

#include "options.h"

namespace verbs3 {

// Runs "verbs3 sync": uploads a directory tree. Returns the exit code. Throws
// Error or Interrupted.
int RunSync(const Options& options);

}  // namespace verbs3

#endif  // VERBS3_SYNC_H_
