// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "engine.h"
#include "nic.h"
#include "rdma.h"
#include "s3.h"

struct Options {
    std::string command;
    std::vector<std::string> args;
    std::string endpoint, profile, region;
    int threads = 8;
    int concurrency = 0; // 0: chosen by autoConcurrency()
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

struct S3Url {
    std::string bucket, key;
};
S3Url parseS3Url(const std::string& url);    // throws Error
S3Url parseS3Prefix(const std::string& url); // the same, but the key is empty or ends with '/'

// What every command sets up first: configuration, NICs and, unless over TCP, RDMA.
struct Session {
    S3Config s3;
    std::vector<Nic> nics; // empty if TCP was asked for and the route uses no RDMA NIC
    std::unique_ptr<Rdma> rdma;
    Session(const Options& opt, bool rdma);
    std::string about() const; // NICs and RDMA settings
private:
    void chooseNics(const Options& opt);
};

// Requests per thread for a given buffer size, unless the user chose a number. Small requests need
// many in flight to fill the link; with large ones that would only waste memory.
int autoConcurrency(const Options& opt, uint64_t bufferSize);

// All return the process exit code.
int runCheck(const Options& opt);
int runCp(const Options& opt);
int runSync(const Options& opt);
int runBench(const Options& opt);
