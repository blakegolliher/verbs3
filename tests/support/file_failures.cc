// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/file_failures.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <utility>

namespace verbs3 {
namespace {

// The function that fails, and the value of errno then.
std::atomic<FileCall> failing_call{FileCall::kNone};
std::atomic<int> error_to_report{0};
// How many calls still work before the first failure.
std::atomic<int> working_calls_left{0};
// How many failed since the last FailFileCalls().
std::atomic<int> failed_calls{0};

// What ShortenReads() got. The first one is 0 unless reads are short.
std::atomic<size_t> most_per_read{0};
std::atomic<size_t> part_size_of_reads{1};
// What ReadsAcrossParts() returns.
std::atomic<int> reads_across_parts{0};

// What ShortenWrites() got, or 0 unless writes are short.
std::atomic<size_t> most_per_write{0};

// What BeforeFileCall() got, or kNone once that has happened.
std::atomic<FileCall> awaited_call{FileCall::kNone};
void (*action_before)() = nullptr;

// Whether FailNextAllocation() still waits for one.
constinit thread_local bool must_fail_allocation = false;

// What WatchDescriptor() got, or -1.
std::atomic<int> watched_descriptor{-1};
// What TimesClosed() returns.
std::atomic<int> times_closed{0};

// Counts this descriptor if somebody watches it.
void NoteClose(int descriptor) {
  if (descriptor == watched_descriptor) {
    ++times_closed;
  }
}

// Returns true if this call has to fail, and sets errno then.
bool MustFail(FileCall call) {
  if (FileCall awaited = call;
      awaited_call.compare_exchange_strong(awaited, FileCall::kNone)) {
    action_before();
  }
  if (failing_call != call || working_calls_left-- > 0) {
    return false;
  }
  const int error = error_to_report == EINTR ? error_to_report.exchange(0)
                                             : error_to_report.load();
  if (error == 0) {
    return false;
  }
  ++failed_calls;
  errno = error;
  return true;
}

// Returns how many bytes a pread() of this size may return.
size_t MostToRead(size_t size, size_t offset) {
  if (most_per_read == 0) {
    return size;
  }
  const size_t part_size = part_size_of_reads;
  if (offset / part_size != (offset + size - 1) / part_size) {
    ++reads_across_parts;
  }
  return std::min<size_t>(size, most_per_read);
}

// Returns how many bytes a pwrite() of this size may take.
size_t MostToWrite(size_t size) {
  return most_per_write == 0 ? size : std::min<size_t>(size, most_per_write);
}

}  // namespace

void FailFileCalls(FileCall call, int error, int working_calls) {
  working_calls_left = working_calls;
  error_to_report = error;
  failed_calls = 0;
  failing_call = call;
}

void StopFileFailures() { failing_call = FileCall::kNone; }

int FailedFileCalls() { return failed_calls; }

void ShortenReads(size_t most, size_t part_size) {
  part_size_of_reads = part_size;
  most_per_read = most;
}

int ReadsAcrossParts() { return reads_across_parts; }

void ShortenWrites(size_t most) { most_per_write = most; }

void FailNextAllocation() { must_fail_allocation = true; }

void WatchDescriptor(int descriptor) {
  times_closed = 0;
  watched_descriptor = descriptor;
}

int TimesClosed() { return times_closed; }

void BeforeFileCall(FileCall call, void (*action)()) {
  action_before = action;
  awaited_call = call;
}

}  // namespace verbs3

using verbs3::FileCall;
using verbs3::MostToRead;
using verbs3::MostToWrite;
using verbs3::MustFail;

// The linker sends calls of f() to __wrap_f(), and calls of __real_f() to f().
//
// NOLINTBEGIN(bugprone-reserved-identifier,readability-identifier-naming)
extern "C" {

int __real_openat(int, const char*, int, mode_t);
int __real_fcntl(int, int, int);
int __real_fstat(int, struct stat*);
int __real_fallocate(int, int, off_t, off_t);
ssize_t __real_pread(int, void*, size_t, off_t);
ssize_t __real_pwrite(int, const void*, size_t, off_t);
int __real_ftruncate(int, off_t);
int __real_fsync(int);
int __real_rename(const char*, const char*);
int __real_close(int);
int __real_closedir(DIR*);

int __wrap_openat(int directory, const char* path, int flags, ...) {
  va_list arguments;
  va_start(arguments, flags);
  const mode_t mode = va_arg(arguments, mode_t);
  va_end(arguments);
  return MustFail(FileCall::kOpenAt)
             ? -1
             : __real_openat(directory, path, flags, mode);
}

int __wrap_fcntl(int file, int command, ...) {
  va_list arguments;
  va_start(arguments, command);
  const int argument = va_arg(arguments, int);
  va_end(arguments);
  return MustFail(FileCall::kFcntl) ? -1
                                    : __real_fcntl(file, command, argument);
}

int __wrap_fstat(int file, struct stat* result) {
  return MustFail(FileCall::kFstat) ? -1 : __real_fstat(file, result);
}

int __wrap_fallocate(int file, int mode, off_t offset, off_t size) {
  return MustFail(FileCall::kFallocate)
             ? -1
             : __real_fallocate(file, mode, offset, size);
}

ssize_t __wrap_pread(int file, void* buffer, size_t size, off_t offset) {
  if (MustFail(FileCall::kPread)) {
    return -1;
  }
  const size_t most = MostToRead(size, static_cast<size_t>(offset));
  if (most < size) {
    __real_fcntl(file, F_SETFL, /*flags=*/0);
  }
  return __real_pread(file, buffer, most, offset);
}

ssize_t __wrap_pwrite(int file, const void* buffer, size_t size, off_t offset) {
  if (MustFail(FileCall::kPwrite)) {
    return -1;
  }
  const size_t most = MostToWrite(size);
  if (most < size) {
    __real_fcntl(file, F_SETFL, /*flags=*/0);
  }
  return __real_pwrite(file, buffer, most, offset);
}

int __wrap_ftruncate(int file, off_t size) {
  return MustFail(FileCall::kFtruncate) ? -1 : __real_ftruncate(file, size);
}

int __wrap_fsync(int file) {
  return MustFail(FileCall::kFsync) ? -1 : __real_fsync(file);
}

int __wrap_rename(const char* from, const char* to) {
  return MustFail(FileCall::kRename) ? -1 : __real_rename(from, to);
}

int __wrap_close(int file) {
  verbs3::NoteClose(file);
  return __real_close(file);
}

int __wrap_closedir(DIR* directory) {
  verbs3::NoteClose(dirfd(directory));
  return __real_closedir(directory);
}

}  // extern "C"
// NOLINTEND(bugprone-reserved-identifier,readability-identifier-naming)

// All other forms of new and delete end up in these, except those for types
// with a special alignment. Nothing here uses them.
void* operator new(size_t size) {
  void* const memory = std::exchange(verbs3::must_fail_allocation, false)
                           ? nullptr
                           : std::malloc(size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }
