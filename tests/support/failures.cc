// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/failures.h"

#include <curl/curl.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <system_error>
#include <thread>

namespace verbs3 {
namespace {

// The function whose calls are counted.
std::atomic<FailingFunction> failing_call{FailingFunction::kNone};
// How often it was called.
std::atomic<int> call_count{0};
// The first and the last call that has to fail. The first call is 1.
std::atomic<int> first_failure{0};
std::atomic<int> last_failure{0};
// Whether this thread called ExemptThread().
constinit thread_local bool is_exempt = false;

// These four are what LiveResources() returns.
std::atomic<int64_t> mapped_bytes{0};
std::atomic<int64_t> reserved_bytes{0};
std::atomic<int> multi_handles{0};
std::atomic<int> easy_handles{0};

// Counts the call, if it is one of those to count. Returns true if it has to
// fail.
bool MustFail(FailingFunction call) {
  if (failing_call != call || is_exempt) {
    return false;
  }
  const int n = ++call_count;
  return n >= first_failure && n <= last_failure;
}

// Counts the calls of this function from now on, and makes these fail.
void FailBetween(FailingFunction call, int first, int last) {
  failing_call = FailingFunction::kNone;
  call_count = 0;
  first_failure = first;
  last_failure = last;
  failing_call = call;
}

}  // namespace

const char* NameOf(FailingFunction call) {
  switch (call) {
    case FailingFunction::kNone:
      return "none";
    case FailingFunction::kMap:
      return "mmap";
    case FailingFunction::kReserve:
      return "mmap to reserve";
    case FailingFunction::kStartThread:
      return "thread start";
    case FailingFunction::kAllocate:
      return "operator new";
    case FailingFunction::kMultiInit:
      return "multi_init";
    case FailingFunction::kEasyInit:
      return "easy_init";
    case FailingFunction::kSetOption:
      return "easy_setopt";
    case FailingFunction::kAppendHeader:
      return "slist_append";
    case FailingFunction::kAdd:
      return "multi_add";
    case FailingFunction::kRemove:
      return "multi_remove";
    case FailingFunction::kPerform:
      return "multi_perform";
    case FailingFunction::kPoll:
      return "multi_poll";
    case FailingFunction::kWakeup:
      return "multi_wakeup";
  }
  return "unknown";
}

void FailNth(FailingFunction call, int n) { FailBetween(call, n, n); }

void FailFrom(FailingFunction call, int n) { FailBetween(call, n, INT_MAX); }

int CallCount() { return call_count; }

void StopFailing() { failing_call = FailingFunction::kNone; }

void ExemptThread() { is_exempt = true; }

Resources LiveResources() {
  return {mapped_bytes, reserved_bytes, multi_handles, easy_handles};
}

}  // namespace verbs3

using verbs3::FailingFunction;
using verbs3::MustFail;

// The linker sends calls of f() to __wrap_f(), and calls of __real_f() to f().
//
// NOLINTBEGIN(bugprone-reserved-identifier,readability-identifier-naming)
extern "C" {

void* __real_mmap(void*, size_t, int, int, int, off_t);
int __real_munmap(void*, size_t);
CURLM* __real_curl_multi_init();
CURLMcode __real_curl_multi_cleanup(CURLM*);
CURL* __real_curl_easy_init();
void __real_curl_easy_cleanup(CURL*);
CURLcode __real_curl_easy_setopt(CURL*, CURLoption, void*);
curl_slist* __real_curl_slist_append(curl_slist*, const char*);
CURLMcode __real_curl_multi_add_handle(CURLM*, CURL*);
CURLMcode __real_curl_multi_remove_handle(CURLM*, CURL*);
CURLMcode __real_curl_multi_perform(CURLM*, int*);
CURLMcode __real_curl_multi_poll(CURLM*, curl_waitfd*, unsigned, int, int*);
CURLMcode __real_curl_multi_wakeup(CURLM*);

void* __wrap_mmap(void* address, size_t size, int protection, int flags, int fd,
                  off_t offset) {
  const bool reserve = (flags & MAP_FIXED) != 0;
  // A failure for want of huge pages is normal and has a fallback.
  if ((flags & MAP_HUGETLB) == 0 &&
      MustFail(reserve ? FailingFunction::kReserve : FailingFunction::kMap)) {
    errno = ENOMEM;
    return MAP_FAILED;
  }
  void* const result =
      __real_mmap(address, size, protection, flags, fd, offset);
  if (result != MAP_FAILED) {
    const auto bytes = static_cast<int64_t>(size);
    if (reserve) {
      verbs3::mapped_bytes -= bytes;
      verbs3::reserved_bytes += bytes;
    } else {
      verbs3::mapped_bytes += bytes;
    }
  }
  return result;
}

int __wrap_munmap(void* address, size_t size) {
  verbs3::mapped_bytes -= static_cast<int64_t>(size);
  return __real_munmap(address, size);
}

CURLM* __wrap_curl_multi_init() {
  if (MustFail(FailingFunction::kMultiInit)) {
    return nullptr;
  }
  ++verbs3::multi_handles;
  return __real_curl_multi_init();
}

CURLMcode __wrap_curl_multi_cleanup(CURLM* handle) {
  --verbs3::multi_handles;
  return __real_curl_multi_cleanup(handle);
}

CURL* __wrap_curl_easy_init() {
  if (MustFail(FailingFunction::kEasyInit)) {
    return nullptr;
  }
  ++verbs3::easy_handles;
  return __real_curl_easy_init();
}

void __wrap_curl_easy_cleanup(CURL* handle) {
  --verbs3::easy_handles;
  __real_curl_easy_cleanup(handle);
}

// Every option takes a pointer or an integer, and x86_64 passes both alike.
CURLcode __wrap_curl_easy_setopt(CURL* handle, CURLoption option, ...) {
  va_list arguments;
  va_start(arguments, option);
  void* const value = va_arg(arguments, void*);
  va_end(arguments);
  return MustFail(FailingFunction::kSetOption)
             ? CURLE_OUT_OF_MEMORY
             : __real_curl_easy_setopt(handle, option, value);
}

curl_slist* __wrap_curl_slist_append(curl_slist* list, const char* line) {
  return MustFail(FailingFunction::kAppendHeader)
             ? nullptr
             : __real_curl_slist_append(list, line);
}

CURLMcode __wrap_curl_multi_add_handle(CURLM* multi, CURL* easy) {
  return MustFail(FailingFunction::kAdd)
             ? CURLM_OUT_OF_MEMORY
             : __real_curl_multi_add_handle(multi, easy);
}

CURLMcode __wrap_curl_multi_remove_handle(CURLM* multi, CURL* easy) {
  return MustFail(FailingFunction::kRemove)
             ? CURLM_BAD_EASY_HANDLE
             : __real_curl_multi_remove_handle(multi, easy);
}

CURLMcode __wrap_curl_multi_perform(CURLM* multi, int* running) {
  return MustFail(FailingFunction::kPerform)
             ? CURLM_INTERNAL_ERROR
             : __real_curl_multi_perform(multi, running);
}

CURLMcode __wrap_curl_multi_poll(CURLM* multi, curl_waitfd* extra,
                                 unsigned count, int milliseconds, int* ready) {
  return MustFail(FailingFunction::kPoll)
             ? CURLM_OUT_OF_MEMORY
             : __real_curl_multi_poll(multi, extra, count, milliseconds, ready);
}

CURLMcode __wrap_curl_multi_wakeup(CURLM* multi) {
  return MustFail(FailingFunction::kWakeup) ? CURLM_WAKEUP_FAILURE
                                            : __real_curl_multi_wakeup(multi);
}

// std::thread::_M_start_thread(std::unique_ptr<_State>, void (*)()), which
// std::jthread uses too. As a member function, it takes `this` first. _State is
// private, but the ABI passes such a pointer by its address, and it stays the
// caller's. So its type doesn't matter here.
void real_start_thread(std::thread* self, void* state, void (*depend)()) __asm__(
    "__real__ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_"
    "StateESt14default_deleteIS1_EEPFvvE");
void wrap_start_thread(std::thread* self, void* state, void (*depend)()) __asm__(
    "__wrap__ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_"
    "StateESt14default_deleteIS1_EEPFvvE");

void wrap_start_thread(std::thread* self, void* state, void (*depend)()) {
  if (MustFail(FailingFunction::kStartThread)) {
    throw std::system_error(EAGAIN, std::generic_category(),
                            "injected thread failure");
  }
  real_start_thread(self, state, depend);
}

}  // extern "C"
// NOLINTEND(bugprone-reserved-identifier,readability-identifier-naming)

// All other forms of new and delete end up in these two, except those for types
// with a special alignment. Nothing here uses them.
void* operator new(size_t size) {
  void* const memory =
      MustFail(FailingFunction::kAllocate) ? nullptr : std::malloc(size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }
