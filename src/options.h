// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The command line
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "protocol.h"
#include "rdma.h"
#include "util.h"

enum class Command {
    kNone, // there is none, or one that doesn't exist, which is args[0] then
    kHelp,
    kVersion,
    kCheck,
    kCp,
    kSync,
    kBench,
};

struct Options {
    Command command = Command::kNone;
    std::vector<std::string> args;
    std::string endpoint, profile, region;
    int threads = 0;     // 0: chosen by planBuffers()
    int concurrency = 0; // the same
    uint64_t partSize = 128 * MIB;
    Transport transport = Transport::kRdma;
    bool compare = false; // bench: first RDMA and then TCP
    bool skipUnchanged = false;
    double duration = 10; // of each bench phase
    bool insecure = false;
    std::string nics; // comma-separated names or addresses; empty: follow the routes to the server
    RdmaSettings rdmaSettings;
    int verbose = 0;

    bool usesRdma() const { return transport == Transport::kRdma || compare; }
};

// Throws Error for everything that isn't clear: options that don't exist or that the command doesn't have, values that
// are missing, wrong or not expected, and options that contradict each other. Nothing is ignored.
Options parseArguments(const std::vector<std::string>& arguments);

std::string usage(); // what --help prints

// "16M", "16MiB" and "16777216" are the same. Fractions are possible, and the result is rounded down to whole bytes.
// Throws Error, also for 0 and for more than 64 bits.
uint64_t parseSize(const std::string& text);
