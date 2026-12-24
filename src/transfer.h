// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What uploads and downloads have in common
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <sys/types.h>

#include "engine.h"
#include "options.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

inline constexpr uint64_t DISK_CHUNK = 1 * MIB; // size of one read or write call

int openDirect(const std::string& path, int flags, mode_t mode = 0); // throws Error

struct Totals {
    uint64_t bytes = 0, parts = 0, largest = 0;
};
void add(Totals& t, uint64_t fileSize, uint64_t partSize);

// partSizeFor() with what the user chose. Says so if it can't be that.
uint64_t choosePartSize(const Options& opt, uint64_t largestFile);

EngineConfig engineConfigFor(const Options& opt, const Session& s, const Totals& t, uint64_t partSize);

// A connection for requests before and after the transfer, which end with Ctrl-C
std::unique_ptr<S3Conn> controlConnection(const Session& s);

// engine.run(). With -v, it also prints what the slots did, and what the NICs counted in `period`. Without it, nothing
// reads the counters.
RunStats runTransfer(const Options& opt, const Session& s, Engine& engine, Source& source, const Progress* progress,
                     const char* period = "this run");

void printSetup(const Options& opt, const Session& s, const Engine& e, double seconds);
void printLimit(const BufferPlan& plan); // if memory keeps the job from being as fast as it could be
void printResult(const char* verb, const RunStats& st, Transport transport, size_t files);

// The two directions of cp
int uploadOne(const Options& opt, const std::string& path, S3Url to);
int downloadOne(const Options& opt, const S3Url& from, const std::string& path);
