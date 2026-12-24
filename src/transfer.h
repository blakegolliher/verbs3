// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What uploads and downloads have in common
#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <sys/types.h>

#include "engine.h"
#include "options.h"

inline constexpr uint64_t MIB = 1024 * 1024;
inline constexpr uint64_t DISK_BLOCK = 4096;    // O_DIRECT alignment
inline constexpr uint64_t DISK_CHUNK = 1 * MIB; // size of one read or write call

[[noreturn]] void throwErrno(const std::string& what);
int openDirect(const std::string& path, int flags, mode_t mode = 0); // throws Error

struct Totals {
    uint64_t bytes = 0, parts = 0, largest = 0;
};
void add(Totals& t, uint64_t fileSize, uint64_t partSize);

inline uint32_t partCount(uint64_t fileSize, uint64_t partSize) // 1 for an empty file
{
    return uint32_t(std::max<uint64_t>(1, (fileSize + partSize - 1) / partSize));
}

// The part size for files of up to this size, within the limits of S3 and of an RDMA token
uint64_t choosePartSize(const Options& opt, uint64_t largestFile);

// Doesn't set up more than the job can use.
EngineConfig engineConfig(const Options& opt, const Totals& t, uint64_t partSize);

// A connection for requests before and after the transfer, which end with Ctrl-C
std::unique_ptr<S3Conn> controlConnection(const Session& s);

// engine.run(), and with -v also what the NICs counted
RunStats runTransfer(const Options& opt, const Session& s, Engine& engine, Source& source, const Progress& progress);

void printSetup(const Options& opt, const Session& s, const Engine& e, uint64_t partSize, double seconds);
void printResult(const char* verb, const RunStats& st, bool rdma, size_t files);

// The two directions of cp
int uploadOne(const Options& opt, const std::string& path, S3Url to);
int downloadOne(const Options& opt, const S3Url& from, const std::string& path);
