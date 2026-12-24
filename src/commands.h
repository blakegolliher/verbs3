// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include "options.h"

// All return the exit code of the program, or throw Error.
int runCheck(const Options& opt);
int runCp(const Options& opt);
int runSync(const Options& opt);
int runBench(const Options& opt);
