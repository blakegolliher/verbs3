// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the commands that move data have in common.
#ifndef VERBS3_TRANSFER_H_
#define VERBS3_TRANSFER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine.h"
#include "options.h"
#include "plan.h"
#include "progress.h"
#include "protocol.h"
#include "run_stats.h"
#include "s3_connection.h"
#include "session.h"
#include "source.h"
#include "util.h"

namespace verbs3 {

// The size of one read or write call.
inline constexpr uint64_t kDiskChunk = 1 * kMib;

// How much there is to transfer, and in which pieces.
struct Workload {
  uint64_t bytes = 0;
  uint64_t largest_file = 0;
  uint64_t part_size = 0;
  uint64_t parts = 0;
};

// Divides files of these sizes into parts. Says so if the parts have to be
// larger than what the user chose. Throws Error if there is no way to do it.
Workload DivideIntoParts(const Options& options,
                         const std::vector<uint64_t>& file_sizes);

// Returns the configuration of an engine for this work. Throws Error if there
// isn't enough memory for it.
EngineConfig EngineConfigFor(const Options& options, const Session& session,
                             const Workload& workload);

// Opens a connection for requests before and after the transfer, which end with
// Ctrl-C. The session must outlive it. Throws Error.
std::unique_ptr<S3Connection> OpenControlConnection(const Session& session);

// Moves the data of the source. With -v, also prints what the slots did and
// what the NICs counted in `period`. Without it, nothing reads the counters.
// Throws Error or Interrupted.
RunStats RunTransfer(const Options& options, const Session& session,
                     Engine& engine, Source& source,
                     const std::optional<Progress>& progress,
                     const std::string& period = "this run");

// Prints what was set up for a transfer and how many seconds that took.
void PrintSetup(const Options& options, const Session& session,
                const Engine& engine, double seconds);
// Prints a note if the lack of memory makes the job slower than it could be.
void PrintLimit(const BufferPlan& plan);
// Prints what was transferred. `verb` is a word such as "Uploaded".
void PrintResult(const std::string& verb, const RunStats& stats,
                 Transport transport, size_t file_count);

}  // namespace verbs3

#endif  // VERBS3_TRANSFER_H_
