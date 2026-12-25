// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Makes calls to the system and to libcurl fail on demand, and counts what was
// acquired and not released. It replaces these functions with the linker option
// --wrap, so the code under test has no traces of it. See CMakeLists.txt.
#ifndef VERBS3_TESTS_SUPPORT_FAILURES_H_
#define VERBS3_TESTS_SUPPORT_FAILURES_H_

#include <cstdint>

namespace verbs3 {

// The functions that can fail.
enum class FailingFunction {
  kNone,
  // mmap() for a new buffer.
  kMap,
  // mmap() that takes the access rights from a retired buffer.
  kReserve,
  // The start of a std::thread or std::jthread.
  kStartThread,
  // Operator new, except on threads that called ExemptThread().
  kAllocate,
  // curl_multi_init().
  kMultiInit,
  // curl_easy_init().
  kEasyInit,
  // curl_easy_setopt().
  kSetOption,
  // curl_slist_append().
  kAppendHeader,
  // curl_multi_add_handle().
  kAdd,
  // curl_multi_remove_handle().
  kRemove,
  // curl_multi_perform().
  kPerform,
  // curl_multi_poll().
  kPoll,
  // curl_multi_wakeup().
  kWakeup,
};

// Returns a name for messages.
const char* NameOf(FailingFunction call);

// Both count the calls of this function from now on. FailNth() makes the n-th
// of them fail, and FailFrom() that one and all later ones. The first is 1. So
// with 0, FailNth() only counts.
void FailNth(FailingFunction call, int n);
void FailFrom(FailingFunction call, int n);
// Returns how many calls were counted.
int CallCount();
// Lets every call work again.
void StopFailing();

// Lets all calls of this thread succeed, uncounted. It is for threads that
// aren't part of what is tested, like those of FakeStore.
void ExemptThread();

// What was acquired and not released.
struct Resources {
  // Of mappings with access rights.
  int64_t mapped_bytes = 0;
  // Of the addresses of retired buffers, which are kept on purpose.
  int64_t reserved_bytes = 0;
  int multi_handles = 0;
  int easy_handles = 0;
};

// Returns what exists at this moment.
Resources LiveResources();

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAILURES_H_
