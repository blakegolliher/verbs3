// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How the user gets to see what a benchmark measured.
#ifndef VERBS3_BENCH_REPORT_H_
#define VERBS3_BENCH_REPORT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "bench_source.h"
#include "cpu_usage.h"

namespace verbs3 {

struct PhaseResult {
  // Such as "RDMA PUT".
  std::string name;
  // The measured time.
  double seconds = 0;
  PhaseCounts counts;
  // In the measured time, if it is known.
  std::optional<CpuUsage> cores;
  // In all of the phase.
  uint64_t retries = 0;
};

// Returns a table with a column for each phase, and notes. What wasn't measured
// is "n/a" there, and never a number.
std::string ResultTable(const std::vector<PhaseResult>& results);

}  // namespace verbs3

#endif  // VERBS3_BENCH_REPORT_H_
