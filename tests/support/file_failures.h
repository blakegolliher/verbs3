// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes calls for files fail on demand. It replaces these functions with the
// linker option --wrap, so the code under test has no traces of it. See
// CMakeLists.txt.
#ifndef VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
#define VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_

namespace verbs3 {

enum class FileCall {
  kNone,
  kOpenAt,
  kFcntl,
  kFstat,
  kPosixFallocate,
  kPread,
  kPwrite,
  kFtruncate,
  kFsync,
  kRename,
};

// The functions below must not be called while other threads use files.

// Makes every call of this function fail with `error` from now on, after
// `working_calls` more that don't. With EINTR only one call fails.
void FailFileCalls(FileCall call, int error, int working_calls = 0);
void StopFileFailures();
// Returns how many calls failed since FailFileCalls().
int FailedFileCalls();

// Makes the next call of this function run `action` before its work.
void BeforeFileCall(FileCall call, void (*action)());

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
