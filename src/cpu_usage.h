// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How much CPU time something takes.
#ifndef VERBS3_CPU_USAGE_H_
#define VERBS3_CPU_USAGE_H_

#include <functional>
#include <optional>
#include <thread>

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

// Measures the CPU use between two moments of the future, on a thread of its
// own.
class CpuSampler {
 public:
  // The functions return the two moments, in the time of Now(), and must not
  // throw. They are called again and again, because the moments may still
  // change, for example to the past if there is nothing more to measure. The
  // constructor throws Error.
  CpuSampler(const std::function<double()>& start,
             const std::function<double()>& end);
  CpuSampler(const CpuSampler&) = delete;
  CpuSampler& operator=(const CpuSampler&) = delete;
  // Also waits for the second moment.
  ~CpuSampler() = default;

  // Waits for the second moment, and returns the cores that were busy, or
  // nothing if the system doesn't tell. Call this only once.
  std::optional<CpuCores> Wait();

 private:
  std::optional<CpuSample> before_;
  std::optional<CpuSample> after_;
  // Last, because it uses the others.
  std::jthread thread_;
};

}  // namespace verbs3

#endif  // VERBS3_CPU_USAGE_H_
