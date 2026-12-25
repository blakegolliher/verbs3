// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What an engine measures in a run, and how the user gets to see it.
#ifndef VERBS3_RUN_STATS_H_
#define VERBS3_RUN_STATS_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace verbs3 {

// How often requests failed for a reason that passed.
struct RetryStats {
  // Requests that had to be sent more than once.
  uint64_t requests = 0;
  // How often they were sent again, all together.
  uint64_t retries = 0;
  // Why, for the first few.
  std::vector<std::string> reasons;
};

// Prints how many retries there were and why, or nothing if there were none.
void PrintRetries(const RetryStats& stats);

// What the request slots did, in seconds, added up over all of them. For the
// rest of the time, the slots had nothing to do.
struct SlotSeconds {
  // Waited for an I/O thread.
  double queue = 0;
  // Was in Fill() or Drain(), but not in a control request there.
  double files = 0;
  // Made control requests in Fill() and Drain(). The pauses between their
  // attempts count, too.
  double control = 0;
  // Made the requests of tasks: every attempt from its start to the complete
  // answer.
  double data = 0;
  // Waited before another attempt.
  double backoff = 0;

  SlotSeconds& operator+=(const SlotSeconds& other);
};

// What one run of an engine did.
struct RunStats {
  uint64_t bytes = 0;
  double seconds = 0;
  size_t slots = 0;
  // Incomplete if the run failed.
  SlotSeconds slot_seconds;
  RetryStats retries;
};

// Returns several lines for the user, or nothing if nothing was measured.
std::string SlotTimeText(const RunStats& stats);

}  // namespace verbs3

#endif  // VERBS3_RUN_STATS_H_
