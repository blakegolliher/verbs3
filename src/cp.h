// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_CP_H_
#define VERBS3_CP_H_

#include "options.h"

namespace verbs3 {

// Runs "verbs3 cp": copies one file to a bucket, or one object from it. Returns
// the exit code. Throws Error or Interrupted.
int RunCp(const Options& options);

}  // namespace verbs3

#endif  // VERBS3_CP_H_
