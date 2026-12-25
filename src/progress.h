// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The line that shows how far a transfer is.
#ifndef VERBS3_PROGRESS_H_
#define VERBS3_PROGRESS_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace verbs3 {

// How much there is to transfer.
struct TransferTotals {
  // Such as "Uploading".
  std::string verb;
  uint64_t total_bytes = 0;
  size_t total_files = 0;
};

// Prints to standard output: on a terminal, one line that changes several times
// a second, otherwise a new line every few seconds.
class ProgressLine {
 public:
  // Without `totals`, it never prints anything. `start` is a time of Now().
  ProgressLine(const std::optional<TransferTotals>& totals, double start);
  ProgressLine(const ProgressLine&) = delete;
  ProgressLine& operator=(const ProgressLine&) = delete;

  // Takes how much is done by now, and prints it if it is time to.
  void Update(uint64_t bytes, size_t files);
  // Prints the last state on a terminal, where the line would otherwise stay as
  // it was a moment before the end.
  void Finish(uint64_t bytes, size_t files, double seconds) const;

 private:
  // Returns the line. The rates are in bytes per second.
  std::string Text(uint64_t bytes, size_t files, double current_rate,
                   double average_rate) const;

  const bool has_totals_;
  const TransferTotals totals_;
  const double start_;
  const bool on_terminal_;
  // When the last line was printed, and the bytes that it shows.
  double shown_at_;
  uint64_t shown_bytes_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_PROGRESS_H_
