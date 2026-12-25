// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How a command ends early, and how it repeats what failed. Everything that can
// take long looks at a flag: requests, waiting, disk access. The engine has a
// flag of its own for each run, which it also sets after an error.
//
// After Ctrl-C a command deletes what it left unfinished, and exits with code
// 130. What is already published stays: an uploaded object, also if it isn't
// verified yet, or a downloaded file with its final name.
#ifndef VERBS3_CANCEL_H_
#define VERBS3_CANCEL_H_

#include <atomic>
#include <string>

#include "util.h"

namespace verbs3 {

// Tells work that takes long to end early. Any thread can set it.
using CancelFlag = std::atomic<bool>;
static_assert(CancelFlag::is_always_lock_free, "The signal handler sets one.");

// Set by Ctrl-C, SIGTERM and SIGHUP, and never cleared. What has to happen even
// then, like deleting temporary objects, doesn't look at it, but has a
// deadline. A second Ctrl-C or SIGTERM ends the program at once, also with exit
// code 130.
//
// It is global, because a signal handler has no other way to reach it.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern CancelFlag interrupted;

// The exit code after Ctrl-C: 128 plus the number of SIGINT, as shells do it.
inline constexpr int kInterruptedExitCode = 130;

// Makes Ctrl-C and SIGTERM set `interrupted`, and SIGHUP unless the program was
// started so that it ignores that. Also makes it ignore SIGPIPE, so that
// writing to a closed connection is an ordinary error.
void InstallSignalHandlers();

// Says that a function ended early because of `interrupted`.
class Interrupted : public Error {
 public:
  // `details` follow the word "interrupted".
  explicit Interrupted(const std::string& details = "")
      : Error("interrupted" + details) {}
};

// Throws Interrupted if `interrupted` is set.
void ThrowIfInterrupted();

// How often a request is sent at most, if it fails for a reason that may pass.
inline constexpr int kMaxAttempts = 4;

// Returns how many seconds to wait before another attempt, after so many failed
// ones: 0.1, 0.4, 1.6, and then 5 every time.
double RetryDelay(int failures);

}  // namespace verbs3

#endif  // VERBS3_CANCEL_H_
