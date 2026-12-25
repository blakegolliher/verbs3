// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "util.h"

namespace verbs3 {

// Like the constructor of std::jthread, but the error says what failed
template<typename Function> std::jthread StartThread(Function&& function)
{
    try {
        return std::jthread(std::forward<Function>(function));
    }
    catch(const std::system_error& e) {
        throw Error(std::string("cannot start a thread: ") + e.what());
    }
}

} // namespace verbs3
