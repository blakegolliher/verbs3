// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How the user gets to see what a benchmark measured.
#ifndef VERBS3_BENCH_REPORT_H_
#define VERBS3_BENCH_REPORT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "bench_source.h"
#include "cpu_usage.h"
#include "protocol.h"
#include "s3_config.h"

namespace verbs3 {

// What a phase of the benchmark measured.
struct PhaseResult {
  // Such as "RDMA PUT".
  std::string name;
  Transport transport = Transport::kRdma;
  // The measured time.
  double seconds = 0;
  PhaseCounts counts;
  // The CPU use in the measured time, or nothing if the system didn't tell.
  std::optional<CpuCores> cores;
  // How often requests were repeated in all of the phase.
  uint64_t retries = 0;
};

// Returns a table with a column for each phase, and notes. What wasn't measured
// is "n/a" there, and never a number.
std::string ResultTable(const std::vector<PhaseResult>& results);

// Returns which payload of these phases was encrypted on the wire, for the
// user, or an empty string if no endpoint is HTTPS. Each of the `slot_count`
// request slots had a path of its own, or shared one if there weren't enough.
std::string EncryptionNote(const S3Config& s3, size_t slot_count,
                           const std::vector<PhaseResult>& results);

}  // namespace verbs3

#endif  // VERBS3_BENCH_REPORT_H_
