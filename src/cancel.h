// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How a command ends early. Everything that can take long looks at a flag: requests, waiting, disk access. The engine
// has a flag of its own for each run, which it also sets after an error.
#pragma once
#include <atomic>

#include "util.h"

using CancelFlag = std::atomic<bool>;
static_assert(CancelFlag::is_always_lock_free, "the signal handler sets one");

// Set by Ctrl-C and SIGTERM, and never cleared. What has to happen even then, like deleting temporary objects, doesn't
// look at it. A second signal ends the program at once, with exit code 130.
extern CancelFlag interrupted;
void installSignalHandlers();
struct Interrupted : Error {
    Interrupted() : Error("interrupted") {}
};

// Waits, but returns soon after the flag is set. Null: nothing can cancel it.
void sleepUnless(const CancelFlag* cancel, double seconds);

// Seconds to wait before another attempt, after so many failed ones: 0.1, 0.4, 1.6, and then 5 every time.
double retryDelay(int failures);
