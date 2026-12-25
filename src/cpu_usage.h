// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How much CPU time something takes.
#ifndef VERBS3_CPU_USAGE_H_
#define VERBS3_CPU_USAGE_H_

#include <optional>

namespace verbs3 {

// Seconds of CPU time.
//
// Much of the cost of TCP is kernel work in interrupts, which the system
// doesn't count for any process. So this process alone would look too cheap.
struct CpuSeconds {
  // What the whole machine did: programs, their system calls, and interrupts.
  double user = 0;
  double kernel = 0;
  double interrupts = 0;
  // What this process did, including its system calls.
  double process = 0;
};

// How many cores were busy on average, with the same parts as CpuSeconds.
struct CpuCores {
  double user = 0;
  double kernel = 0;
  double interrupts = 0;
  double process = 0;
};

// The CPU time that was used up to some moment, since the machine and the
// process started.
struct CpuSample {
  // When this was, in the time of Now().
  double time = 0;
  CpuSeconds used;
};

// Returns the CPU time that was used up to now, or nothing if the system
// doesn't tell.
std::optional<CpuSample> SampleCpu() noexcept;

// Returns how many cores were busy on average between two samples, or nothing
// if one is missing.
std::optional<CpuCores> CoresBetween(const std::optional<CpuSample>& before,
                                     const std::optional<CpuSample>& after);

}  // namespace verbs3

#endif  // VERBS3_CPU_USAGE_H_
