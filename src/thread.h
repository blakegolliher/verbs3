// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_THREAD_H_
#define VERBS3_THREAD_H_

#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "util.h"

namespace verbs3 {

// Starts a thread like the constructor of std::jthread, but throws an Error
// that says what failed. The function must not throw.
template <typename Function>
std::jthread StartThread(Function&& function) {
  try {
    return std::jthread(std::forward<Function>(function));
  } catch (const std::system_error& e) {
    throw Error(std::string("cannot start a thread: ") + e.what());
  }
}

}  // namespace verbs3

#endif  // VERBS3_THREAD_H_
