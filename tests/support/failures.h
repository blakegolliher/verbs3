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

enum class Call {
  kNone,
  kMap,           // mmap() for a new buffer
  kReserve,       // mmap() that takes the access rights from a retired buffer
  kStartThread,   // std::thread and std::jthread
  kAllocate,      // operator new, except on threads that called ExemptThread()
  kMultiInit,     // curl_multi_init()
  kEasyInit,      // curl_easy_init()
  kSetOption,     // curl_easy_setopt()
  kAppendHeader,  // curl_slist_append()
  kAdd,           // curl_multi_add_handle()
  kRemove,        // curl_multi_remove_handle()
  kPerform,       // curl_multi_perform()
  kPoll,          // curl_multi_poll()
  kWakeup,        // curl_multi_wakeup()
};
const char* NameOf(Call call);

// Counts calls from now on, and lets the n-th one fail (1 is the first), or all
// from the n-th on.
void FailNth(Call call, int n, bool all_later_ones = false);
int CallsSinceFailNth();  // of that function
void StopFailing();

// For threads that aren't part of what is tested, like those of FakeStore
void ExemptThread();

struct Resources {
  int64_t mapped_bytes = 0;    // with access rights
  int64_t reserved_bytes = 0;  // addresses of retired buffers, kept on purpose
  int multi_handles = 0;
  int easy_handles = 0;
};
Resources LiveResources();

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAILURES_H_
