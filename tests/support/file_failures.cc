// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/file_failures.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <utility>

namespace verbs3 {
namespace {

// Set only while no other thread runs
std::string failing_function;
std::atomic<int> error_to_report{0};
std::atomic<int> failed_calls{0};
std::atomic<int> working_calls{0};  // that come before the first failure
std::string awaited_function;       // the same
std::function<void()> action_before;

// Returns the error for this call, or 0 if it has to work.
int ErrorFor(const char* function) {
  if (awaited_function == function && action_before) {
    std::exchange(action_before, nullptr)();
  }
  if (failing_function != function || working_calls-- > 0) {
    return 0;
  }
  const int error = error_to_report == EINTR ? error_to_report.exchange(0)
                                             : error_to_report.load();
  failed_calls += error == 0 ? 0 : 1;
  return error;
}

bool MustFail(const char* function) {
  const int error = ErrorFor(function);
  if (error != 0) {
    errno = error;
  }
  return error != 0;
}

}  // namespace

void FailFileCalls(const std::string& function, int error, int working) {
  failing_function = function;
  working_calls = working;
  error_to_report = error;
  failed_calls = 0;
}

void StopFileFailures() { failing_function.clear(); }

int FailedFileCalls() { return failed_calls; }

void BeforeFileCall(const std::string& function, std::function<void()> action) {
  awaited_function = function;
  action_before = std::move(action);
}

}  // namespace verbs3

extern "C" {

int __real_openat(int, const char*, int, mode_t);
int __real_fcntl(int, int, int);
int __real_fstat(int, struct stat*);
int __real_posix_fallocate(int, off_t, off_t);
ssize_t __real_pread(int, void*, size_t, off_t);
ssize_t __real_pwrite(int, const void*, size_t, off_t);
int __real_ftruncate(int, off_t);
int __real_fsync(int);
int __real_rename(const char*, const char*);

int __wrap_openat(int directory, const char* path, int flags, ...) {
  va_list arguments;
  va_start(arguments, flags);
  const mode_t mode = va_arg(arguments, mode_t);
  va_end(arguments);
  return verbs3::MustFail("openat")
             ? -1
             : __real_openat(directory, path, flags, mode);
}

int __wrap_fcntl(int file, int command, ...) {
  va_list arguments;
  va_start(arguments, command);
  const int argument = va_arg(arguments, int);
  va_end(arguments);
  return verbs3::MustFail("fcntl") ? -1 : __real_fcntl(file, command, argument);
}

int __wrap_fstat(int file, struct stat* result) {
  return verbs3::MustFail("fstat") ? -1 : __real_fstat(file, result);
}

int __wrap_posix_fallocate(int file, off_t offset, off_t size) {
  const int error = verbs3::ErrorFor("posix_fallocate");
  return error != 0 ? error : __real_posix_fallocate(file, offset, size);
}

ssize_t __wrap_pread(int file, void* buffer, size_t size, off_t offset) {
  return verbs3::MustFail("pread") ? -1
                                   : __real_pread(file, buffer, size, offset);
}

ssize_t __wrap_pwrite(int file, const void* buffer, size_t size, off_t offset) {
  return verbs3::MustFail("pwrite") ? -1
                                    : __real_pwrite(file, buffer, size, offset);
}

int __wrap_ftruncate(int file, off_t size) {
  return verbs3::MustFail("ftruncate") ? -1 : __real_ftruncate(file, size);
}

int __wrap_fsync(int file) {
  return verbs3::MustFail("fsync") ? -1 : __real_fsync(file);
}

int __wrap_rename(const char* from, const char* to) {
  return verbs3::MustFail("rename") ? -1 : __real_rename(from, to);
}

}  // extern "C"
