// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "engine.h"
#include "nic.h"
#include "plan.h"
#include "rdma.h"
#include "s3.h"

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
    // The buffers for this many requests of up to this size, with all that the user chose. Throws Error.
    BufferPlan plan(const Options& opt, uint64_t requestSize, uint64_t requests = UINT64_MAX) const;
private:
    void chooseNics(const Options& opt);
};

// All return the process exit code.
int runCheck(const Options& opt);
int runCp(const Options& opt);
int runSync(const Options& opt);
int runBench(const Options& opt);
