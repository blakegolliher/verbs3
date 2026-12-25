// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_BENCH_REPORT_H_
#define VERBS3_BENCH_REPORT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "bench_source.h"

namespace verbs3 {

// How many cores were busy on average. The first three are those of the whole
// machine. Much of the cost of TCP is kernel work in interrupts that is not
// charged to any process, so the process alone would look too cheap.
struct CpuCores {
  double user = 0, kernel = 0, interrupts = 0;
  double process = 0;
};

struct PhaseResult {
  std::string name;    // "RDMA PUT"
  double seconds = 0;  // the measured time
  PhaseCounts counts;
  std::optional<CpuCores> cpu;  // in the measured time, if it is known
  uint64_t retries = 0;         // in all of the phase
};

// A table with a column for each phase, and notes. What wasn't measured is
// "n/a", and never a number.
std::string ResultTable(const std::vector<PhaseResult>& results);

}  // namespace verbs3

#endif  // VERBS3_BENCH_REPORT_H_
