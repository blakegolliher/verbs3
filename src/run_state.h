// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the threads of an engine have in common during a run.
#ifndef VERBS3_RUN_STATE_H_
#define VERBS3_RUN_STATE_H_

#include <exception>
#include <mutex>
#include <string>

#include "cancel.h"
#include "run_stats.h"

namespace verbs3 {

// Whether the run goes on, why it ended, and how often a request had to be
// repeated. Every function can be called from any thread, except Reset().
//
// No exception may leave a thread, so this is where they all go: Contain()
// keeps the first one, and ThrowFailure() throws it on the thread of the
// caller.
class RunState {
 public:
  RunState() = default;
  RunState(const RunState&) = delete;
  RunState& operator=(const RunState&) = delete;

  // Forgets the last run. No other thread may use this meanwhile.
  void Reset();

  // Ends the run. Only the first failure is kept.
  void Fail(std::exception_ptr failure) noexcept;
  // Calls `step()`. If it throws, that ends the run.
  template <typename Step>
  void Contain(const Step& step) noexcept {
    try {
      step();
    } catch (...) {
      Fail(std::current_exception());
    }
  }
  // Throws the failure, if there is one, and forgets it. What isn't an Error
  // becomes one.
  void ThrowFailure();

  // Returns true if the run has to end.
  bool stopped() const { return stop_; }
  // Returns what stopped() looks at. It lives as long as this object.
  const CancelFlag& stop_flag() const { return stop_; }

  // Notes that a request has to be repeated, after so many failed attempts.
  void AddRetry(int failures, const std::string& problem);
  // Returns what AddRetry() has noted since Reset().
  RetryStats retries() const;

 private:
  CancelFlag stop_{false};
  mutable std::mutex mutex_;
  std::exception_ptr failure_;  // Guarded by mutex_.
  RetryStats retries_;          // Guarded by mutex_.
};

}  // namespace verbs3

#endif  // VERBS3_RUN_STATE_H_
