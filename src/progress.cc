// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "progress.h"

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include "util.h"

namespace verbs3 {
namespace {

// The seconds between two lines, on a terminal and elsewhere.
constexpr double kTerminalIntervalSeconds = 0.25;
constexpr double kOtherIntervalSeconds = 5;

// Moves to the start of the line and deletes it.
constexpr char kStartOver[] = "\r\033[K";

}  // namespace

ProgressLine::ProgressLine(const std::optional<TransferTotals>& totals,
                           double start)
    : has_totals_(totals.has_value()),
      totals_(totals.value_or(TransferTotals{})),
      start_(start),
      on_terminal_(isatty(STDOUT_FILENO) == 1),
      shown_at_(start) {}

void ProgressLine::Update(uint64_t bytes, size_t files) {
  const double now = Now();
  const double interval =
      on_terminal_ ? kTerminalIntervalSeconds : kOtherIntervalSeconds;
  if (!has_totals_ || now - shown_at_ < interval) {
    return;
  }
  const double current_rate =
      static_cast<double>(bytes - shown_bytes_) / (now - shown_at_);
  const double average_rate = static_cast<double>(bytes) / (now - start_);
  const std::string text = Text(bytes, files, current_rate, average_rate);
  if (on_terminal_) {
    std::printf("%s%s", kStartOver, text.c_str());
  } else {
    std::printf("%s\n", text.c_str());
  }
  std::fflush(stdout);
  shown_at_ = now;
  shown_bytes_ = bytes;
}

void ProgressLine::Finish(uint64_t bytes, size_t files, double seconds) const {
  if (!has_totals_ || !on_terminal_) {
    return;
  }
  const double rate = static_cast<double>(bytes) / seconds;
  std::printf("%s%s\n", kStartOver, Text(bytes, files, rate, rate).c_str());
  std::fflush(stdout);
}

std::string ProgressLine::Text(uint64_t bytes, size_t files,
                               double current_rate, double average_rate) const {
  const double percent = totals_.total_bytes == 0
                             ? 100
                             : 100 * static_cast<double>(bytes) /
                                   static_cast<double>(totals_.total_bytes);
  return StrFormat(
      "%s %3.0f%%  %s / %s  %.2f GB/s now, %.2f GB/s average, %zu/%zu files",
      totals_.verb.c_str(), percent, HumanBytes(bytes).c_str(),
      HumanBytes(totals_.total_bytes).c_str(), current_rate / 1.0e9,
      average_rate / 1.0e9, files, totals_.total_files);
}

}  // namespace verbs3
