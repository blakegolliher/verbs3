// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cpu_usage.h"

#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>

#include "thread.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns the time in seconds.
double Seconds(const timeval& time) {
  return static_cast<double>(time.tv_sec) +
         static_cast<double>(time.tv_usec) / 1.0e6;
}

// Sleeps until `time()`. Calls it after each step, because it can change.
void SleepUntil(const std::function<double()>& time) {
  constexpr double kMaxStepSeconds = 0.05;
  double left = time() - Now();
  while (left > 0) {
    std::this_thread::sleep_for(
        std::chrono::duration<double>(std::min(left, kMaxStepSeconds)));
    left = time() - Now();
  }
}

}  // namespace

std::optional<CpuSample> SampleCpu() noexcept {
  try {
    // The first line has the sums of all cores, in ticks:
    // cpu  user nice system idle iowait irq softirq ...
    std::ifstream file("/proc/stat");
    std::string name;
    double user = 0;
    double nice = 0;
    double system = 0;
    double idle = 0;
    double io_wait = 0;
    double hard_interrupts = 0;
    double soft_interrupts = 0;
    file >> name >> user >> nice >> system >> idle >> io_wait >>
        hard_interrupts >> soft_interrupts;
    rusage process{};
    if (!file || name != "cpu" || getrusage(RUSAGE_SELF, &process) != 0) {
      return std::nullopt;
    }
    const double ticks_per_second = static_cast<double>(sysconf(_SC_CLK_TCK));
    CpuSample sample;
    sample.time = Now();
    sample.used.user = (user + nice) / ticks_per_second;
    sample.used.kernel = system / ticks_per_second;
    sample.used.interrupts =
        (hard_interrupts + soft_interrupts) / ticks_per_second;
    sample.used.process = Seconds(process.ru_utime) + Seconds(process.ru_stime);
    return sample;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<CpuCores> CoresBetween(const std::optional<CpuSample>& before,
                                     const std::optional<CpuSample>& after) {
  if (!before || !after || after->time <= before->time) {
    return std::nullopt;
  }
  const double seconds = after->time - before->time;
  const CpuSeconds& start = before->used;
  const CpuSeconds& end = after->used;
  CpuCores cores;
  cores.user = (end.user - start.user) / seconds;
  cores.kernel = (end.kernel - start.kernel) / seconds;
  cores.interrupts = (end.interrupts - start.interrupts) / seconds;
  cores.process = (end.process - start.process) / seconds;
  return cores;
}

CpuSampler::CpuSampler(const std::function<double()>& start,
                       const std::function<double()>& end)
    : thread_(StartThread([this, start, end] {
        SleepUntil(start);
        before_ = SampleCpu();
        SleepUntil(end);
        after_ = SampleCpu();
      })) {}

std::optional<CpuCores> CpuSampler::Wait() {
  thread_.join();
  return CoresBetween(before_, after_);
}

}  // namespace verbs3
