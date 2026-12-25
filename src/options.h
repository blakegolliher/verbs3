// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The command line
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
  kNone,  // there is none, or one that doesn't exist, which is args[0] then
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
  int threads = 0;      // 0: chosen by PlanBuffers()
  int concurrency = 0;  // the same
  uint64_t part_size = 128 * kMib;
  Transport transport = Transport::kRdma;
  bool compare = false;  // bench: first RDMA and then TCP
  bool skip_unchanged = false;
  double duration = 10;  // of each bench phase
  bool insecure = false;
  // comma-separated names or addresses; empty: follow the routes to the server
  std::string nics;
  RdmaSettings rdma_settings;
  int verbose = 0;
  // Where the system describes its NICs. No option, only for tests.
  std::string sysfs = "/sys";

  bool UsesRdma() const { return transport == Transport::kRdma || compare; }
};

// Throws Error for everything that isn't clear: options that don't exist or
// that the command doesn't have, values that are missing, wrong or not
// expected, and options that contradict each other. If an option is there more
// than once, the last one counts. Nothing else is ignored.
Options ParseArguments(const std::vector<std::string>& arguments);

std::string Usage();  // what --help prints

// "16M", "16MiB" and "16777216" are the same. Fractions are possible, and the
// result is rounded down to whole bytes. Throws Error, also for 0 and for more
// than 64 bits.
uint64_t ParseSize(const std::string& text);

}  // namespace verbs3

#endif  // VERBS3_OPTIONS_H_
