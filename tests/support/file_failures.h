// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes calls for files fail on demand, with the linker option --wrap. See
// CMakeLists.txt.
#ifndef VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
#define VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_

#include <functional>
#include <string>

namespace verbs3 {

// Every call of this function fails from now on, after `working` more that
// don't: "openat", "fcntl", "fstat", "posix_fallocate", "pread", "pwrite",
// "ftruncate", "fsync" or "rename". With EINTR only one call fails.
void FailFileCalls(const std::string& function, int error, int working = 0);
void StopFileFailures();
int FailedFileCalls();

// The next call of this function does its work after `action`.
void BeforeFileCall(const std::string& function, std::function<void()> action);

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
