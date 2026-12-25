// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Threads for work that can block: the disk, and control requests in the middle
// of a transfer.
#ifndef VERBS3_IO_POOL_H_
#define VERBS3_IO_POOL_H_

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "cancel.h"
#include "s3_config.h"
#include "s3_connection.h"

namespace verbs3 {

// Runs jobs in the order in which they come, as many at a time as there are
// threads.
class IoPool {
 public:
  // Runs on one of the threads, with a connection that belongs to it. Must not
  // throw.
  using Job = std::function<void(S3Connection& control)>;

  // Requests on the connections end when `*cancel` is true. `*s3` and `*cancel`
  // must outlive the pool. Throws Error.
  IoPool(const S3Config* s3, size_t thread_count, const CancelFlag* cancel);
  IoPool(const IoPool&) = delete;
  IoPool& operator=(const IoPool&) = delete;
  // Finishes the jobs that are left. But the engine leaves none, because it
  // waits for the jobs of a run before the run ends.
  ~IoPool() = default;

  // Adds a job, which some thread runs soon. If this throws, the job will never
  // run.
  void Submit(Job job);

 private:
  // Runs jobs until the pool ends. This is what each thread does.
  void Work(const std::stop_token& stop, S3Connection& control);

  // One for each thread.
  std::vector<std::unique_ptr<S3Connection>> connections_;
  std::mutex mutex_;
  std::condition_variable_any job_added_;
  std::deque<Job> jobs_;  // Guarded by mutex_.
  // Last, so that they end before anything they use.
  std::vector<std::jthread> threads_;
};

}  // namespace verbs3

#endif  // VERBS3_IO_POOL_H_
