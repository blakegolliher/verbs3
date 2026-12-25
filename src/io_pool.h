// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_IO_POOL_H_
#define VERBS3_IO_POOL_H_

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "cancel.h"
#include "s3.h"

namespace verbs3 {

// Threads for work that can block: the disk, and control requests in the middle
// of a transfer.
class IoPool {
 public:
  // Runs on one of the threads, with a connection that belongs to it. Must not
  // throw.
  using Job = std::function<void(S3Conn& control)>;

  // Requests on the connections end when `cancel` is set. Throws Error.
  IoPool(const S3Config& s3, size_t threads, const CancelFlag& cancel);
  // Finishes the jobs that are left, but the engine leaves none: it waits for
  // the jobs of a run before the run ends.
  ~IoPool() = default;
  IoPool(const IoPool&) = delete;
  IoPool& operator=(const IoPool&) = delete;

  void Submit(Job job);  // if it throws, the job will never run

 private:
  void Work(const std::stop_token& stop, S3Conn& control);

  std::vector<std::unique_ptr<S3Conn>> connections_;  // one for each thread
  std::mutex mutex_;
  std::condition_variable_any ready_;
  std::deque<Job> queue_;  // guarded by mutex
  // last, so that they end before anything they use
  std::vector<std::jthread> threads_;
};

}  // namespace verbs3

#endif  // VERBS3_IO_POOL_H_
