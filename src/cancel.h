// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How a command ends early. Everything that can take long looks at a flag:
// requests, waiting, disk access. The engine has a flag of its own for each
// run, which it also sets after an error.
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

using CancelFlag = std::atomic<bool>;
static_assert(CancelFlag::is_always_lock_free, "The signal handler sets one.");

// Set by Ctrl-C and SIGTERM, and never cleared. What has to happen even then,
// like deleting temporary objects, doesn't look at it, but has a deadline. A
// second signal ends the program at once, also with exit code 130.
//
// It is global, because a signal handler has no other way to reach it.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern CancelFlag interrupted;
void InstallSignalHandlers();

// What a function throws that stopped because of `interrupted`.
class Interrupted : public Error {
 public:
  // `details` follow the word "interrupted".
  explicit Interrupted(const std::string& details = "")
      : Error("interrupted" + details) {}
};
void ThrowIfInterrupted();

// Returns how many seconds to wait before another attempt, after so many failed
// ones: 0.1, 0.4, 1.6, and then 5 every time.
double RetryDelay(int failures);

}  // namespace verbs3

#endif  // VERBS3_CANCEL_H_
