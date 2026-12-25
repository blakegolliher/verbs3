// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Whether the CPU time that bench reports is that of a known load.
#include "cpu_usage.h"

#include <ctime>
#include <optional>

#include "support/testing.h"

namespace verbs3 {
namespace {

// Keeps the CPU busy until this process has used so much time of it. So it
// doesn't matter how often others get the CPU meanwhile.
void Burn(double seconds) {
  const std::clock_t end =
      std::clock() + static_cast<std::clock_t>(seconds * CLOCKS_PER_SEC);
  while (std::clock() < end) {
  }
}

TEST(AKnownLoadIsMeasured) {
  constexpr double kSeconds = 0.4;
  const std::optional<CpuSample> before = SampleCpu();
  Burn(kSeconds);
  const std::optional<CpuSample> after = SampleCpu();
  const std::optional<CpuCores> cores = CoresBetween(before, after);
  if (!cores) {
    EXPECT(cores.has_value());
    return;
  }
  const double elapsed = after->time - before->time;
  EXPECT_GE(cores->process * elapsed, kSeconds * 0.95);
  EXPECT_LT(cores->process * elapsed, kSeconds * 1.5);
  // The kernel counts this in ticks, and everything else on the machine adds to
  // it.
  EXPECT_GE((cores->user + cores->kernel) * elapsed, kSeconds * 0.5);
}

TEST(CoresAreSecondsPerSecond) {
  const CpuSample before = {
      .time = 10,
      .used = {.user = 1, .kernel = 2, .interrupts = 3, .process = 4}};
  const CpuSample after = {
      .time = 12,
      .used = {.user = 9, .kernel = 6, .interrupts = 4, .process = 5}};
  const std::optional<CpuCores> cores = CoresBetween(before, after);
  EXPECT(cores.has_value());
  const CpuCores measured = cores.value_or(CpuCores());
  EXPECT_EQ(measured.user, 4);
  EXPECT_EQ(measured.kernel, 2);
  EXPECT_EQ(measured.interrupts, 0.5);
  EXPECT_EQ(measured.process, 0.5);
  EXPECT(!CoresBetween(std::nullopt, after));
  EXPECT(!CoresBetween(before, std::nullopt));
  EXPECT(!CoresBetween(before, before));
}

}  // namespace
}  // namespace verbs3
