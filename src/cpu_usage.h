// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How much CPU time something takes.
#ifndef VERBS3_CPU_USAGE_H_
#define VERBS3_CPU_USAGE_H_

#include <optional>

namespace verbs3 {

// CPU time in seconds, or in seconds per second, which is the number of cores
// that were busy on average. The first three are those of the whole machine.
// Much of the cost of TCP is kernel work in interrupts that is not charged to
// any process, so the process alone would look too cheap.
struct CpuUsage {
  double user = 0;
  double kernel = 0;
  double interrupts = 0;
  double process = 0;
};

// What was used up to some moment, since the machine and the process started.
struct CpuSample {
  // When this was, in the time of Now().
  double time = 0;
  CpuUsage used;
};

// Returns nothing if the system doesn't tell.
std::optional<CpuSample> SampleCpu() noexcept;

// Returns how many cores were busy between two samples, or nothing if one is
// missing.
std::optional<CpuUsage> CoresBetween(const std::optional<CpuSample>& before,
                                     const std::optional<CpuSample>& after);

}  // namespace verbs3

#endif  // VERBS3_CPU_USAGE_H_
