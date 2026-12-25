// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "run_stats.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>

#include "util.h"

namespace verbs3 {

void PrintRetries(const RetryStats& stats) {
  if (stats.retries == 0) {
    return;
  }
  std::printf("%" PRIu64 " request%s had to be retried", stats.requests,
              stats.requests == 1 ? "" : "s");
  if (stats.retries > stats.requests) {
    std::printf(", %" PRIu64 " times in all", stats.retries);
  }
  std::printf(":\n");
  for (const std::string& reason : stats.reasons) {
    std::printf("  %s\n", reason.c_str());
  }
  if (stats.retries > stats.reasons.size()) {
    std::printf("  ...\n");
  }
}

SlotSeconds& SlotSeconds::operator+=(const SlotSeconds& other) {
  queue += other.queue;
  files += other.files;
  control += other.control;
  data += other.data;
  backoff += other.backoff;
  return *this;
}

std::string SlotTimeText(const RunStats& stats) {
  if (stats.slots == 0 || stats.seconds <= 0) {
    return "";
  }
  const SlotSeconds& sum = stats.slot_seconds;
  const double busy =
      sum.queue + sum.files + sum.control + sum.data + sum.backoff;
  const double all = static_cast<double>(stats.slots) * stats.seconds;
  const struct {
    double seconds;
    const char* activity;
  } parts[] = {
      {sum.data, "moved data"},
      {sum.files, "read or wrote files"},
      {sum.queue, "waited for an I/O thread"},
      {sum.control, "made control requests"},
      {sum.backoff, "waited before another attempt"},
      {std::max(0.0, all - busy), "had nothing to do"},
  };
  std::string text =
      StrFormat("Of the %zu request slots, on average over %.2f s:\n",
                stats.slots, stats.seconds);
  for (const auto& [seconds, activity] : parts) {
    text += StrFormat("  %8.2f  %s\n", seconds / stats.seconds, activity);
  }
  return text;
}

}  // namespace verbs3
