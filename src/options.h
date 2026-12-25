// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The command line.
#ifndef VERBS3_OPTIONS_H_
#define VERBS3_OPTIONS_H_

#include <cstdint>
#include <string>
#include <vector>

#include "protocol.h"
#include "rdma.h"
#include "util.h"

namespace verbs3 {

enum class Command {
  // There is none, or one that doesn't exist. Then that is the first of
  // Options::arguments.
  kNone,
  kHelp,
  kVersion,
  kCheck,
  kCp,
  kSync,
  kBench,
};

struct Options {
  Command command = Command::kNone;
  // What follows the command, without the options.
  std::vector<std::string> arguments;

  // Comma-separated URLs.
  std::string endpoints;
  std::string profile;
  std::string region;
  bool insecure = false;

  Transport transport = Transport::kRdma;
  // 0 leaves the choice to PlanBuffers(), also for the next one.
  int threads = 0;
  int concurrency = 0;
  uint64_t part_size = 128 * kMib;
  bool skip_unchanged = false;
  // Lets bench run RDMA and then TCP.
  bool compare = false;
  // The seconds of each bench phase.
  double duration = 10;

  // Comma-separated names or addresses. Empty means those that the routes to
  // the server use.
  std::string nics;
  RdmaSettings rdma_settings;
  int verbose = 0;

  // ---- Not on the command line. Only tests change these. ----

  // Each phase of bench runs for this many seconds before measuring starts.
  // Counting from a standing start would miss the requests that are in flight
  // at the end, which is a lot of data with large parts. And after some idle
  // minutes, a server can need more than a second until it takes uploads at
  // full speed.
  double warmup = 3;
  // Where the system describes its NICs.
  std::string sysfs = "/sys";

  bool UsesRdma() const { return transport == Transport::kRdma || compare; }
};

// Throws Error for everything that isn't clear: options that don't exist or
// that the command doesn't have, values that are missing, wrong or not
// expected, and options that contradict each other. If an option is there more
// than once, the last one counts. Nothing else is ignored.
Options ParseArguments(const std::vector<std::string>& arguments);

// Returns what --help prints.
std::string Usage();

// Returns the number of bytes. "16M", "16MiB" and "16777216" are the same.
// Fractions are possible, and the result is rounded down to whole bytes. Throws
// Error, also for 0 and for more than 64 bits.
uint64_t ParseSize(const std::string& text);

}  // namespace verbs3

#endif  // VERBS3_OPTIONS_H_
