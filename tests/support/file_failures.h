// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes calls for files fail on demand. It replaces these functions with the
// linker option --wrap, so the code under test has no traces of it. See
// CMakeLists.txt.
#ifndef VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
#define VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_

#include <cstddef>

namespace verbs3 {

// The functions that can fail.
enum class FileCall {
  kNone,
  kOpenAt,
  kFcntl,
  kFstat,
  kFallocate,
  kPread,
  kPwrite,
  kFtruncate,
  kFsync,
  kRename,
};

// FailFileCalls() and StopFileFailures() must not be called while other threads
// use files.

// Makes every call of this function fail with `error` from now on, after
// `working_calls` more that don't. With EINTR only one call fails.
void FailFileCalls(FileCall call, int error, int working_calls = 0);
// Lets every call work again.
void StopFileFailures();
// Returns how many calls failed since FailFileCalls().
int FailedFileCalls();

// Makes every later pread() return at most `most` bytes, as FUSE may do. Counts
// the calls that ask for bytes on both sides of a multiple of `part_size`.
// Files lose direct I/O then, because it can't go on at an odd place.
void ShortenReads(size_t most, size_t part_size);
// Returns how many of these calls there were.
int ReadsAcrossParts();

// Makes every later pwrite() take at most `most` bytes, with the same loss of
// direct I/O.
void ShortenWrites(size_t most);

// Makes the next operator new of this thread fail.
void FailNextAllocation();

// Counts from now on how often this open descriptor is closed.
void WatchDescriptor(int descriptor);
// Returns how often that was tried since then, also by closedir().
int TimesClosed();

// Makes the next call of this function run `action` before its work. An earlier
// action that is still waiting for its call is forgotten.
void BeforeFileCall(FileCall call, void (*action)());

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FILE_FAILURES_H_
