// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include "options.h"

// All return the exit code of the program, or throw Error.
int RunCheck(const Options& opt);
int RunCp(const Options& opt);
int RunSync(const Options& opt);
int RunBench(const Options& opt);
