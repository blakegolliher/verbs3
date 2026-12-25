// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What uploads and downloads have in common
#ifndef VERBS3_TRANSFER_H_
#define VERBS3_TRANSFER_H_

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <string>

#include "engine.h"
#include "options.h"
#include "s3_url.h"
#include "session.h"
#include "util.h"

namespace verbs3 {

// size of one read or write call
inline constexpr uint64_t kDiskChunk = 1 * kMib;

// throws Error
int OpenDirect(const std::string& path, int flags, mode_t mode = 0);

struct Totals {
  uint64_t bytes = 0, parts = 0, largest = 0;
};
void Add(Totals& t, uint64_t file_size, uint64_t part_size);

// PartSizeFor() with what the user chose. Says so if it can't be that.
uint64_t ChoosePartSize(const Options& opt, uint64_t largest_file);

EngineConfig EngineConfigFor(const Options& opt, const Session& s,
                             const Totals& t, uint64_t part_size);

// A connection for requests before and after the transfer, which end with
// Ctrl-C
std::unique_ptr<S3Conn> ControlConnection(const Session& s);

// engine.Run(). With -v, it also prints what the slots did, and what the NICs
// counted in `period`. Without it, nothing reads the counters.
RunStats RunTransfer(const Options& opt, const Session& s, Engine& engine,
                     Source& source, const Progress* progress,
                     const char* period = "this run");

void PrintSetup(const Options& opt, const Session& s, const Engine& e,
                double seconds);
// if memory keeps the job from being as fast as it could be
void PrintLimit(const BufferPlan& plan);
void PrintResult(const char* verb, const RunStats& st, Transport transport,
                 size_t files);

// The two directions of cp
int UploadOne(const Options& opt, const std::string& path, S3Url to);
int DownloadOne(const Options& opt, const S3Url& from, const std::string& path);

}  // namespace verbs3

#endif  // VERBS3_TRANSFER_H_
