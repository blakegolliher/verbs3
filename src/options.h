// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "rdma.h"

struct Options {
    std::string command;
    std::vector<std::string> args;
    std::string endpoint, profile, region;
    int threads = 0;     // 0: chosen by planBuffers()
    int concurrency = 0; // the same
    uint64_t partSize = 128 * 1024 * 1024;
    bool rdma = true;
    bool skipUnchanged = false;
    bool compare = false;
    double duration = 10; // of each bench phase
    bool insecure = false;
    std::string nics; // comma-separated names or addresses; empty: follow the routes to the server
    RdmaSettings rdmaSettings;
    int verbose = 0;
};
