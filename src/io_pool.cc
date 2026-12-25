// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "io_pool.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

#include "cancel.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "thread.h"

namespace verbs3 {

IoPool::IoPool(const S3Config* s3, size_t thread_count,
               const CancelFlag* cancel) {
  // Before the first thread starts, because an exception couldn't leave a
  // thread.
  for (size_t i = 0; i < thread_count; ++i) {
    connections_.push_back(std::make_unique<S3Connection>(s3, i));
    connections_.back()->CancelOn(cancel);
  }
  threads_.reserve(thread_count);
  for (const auto& connection : connections_) {
    S3Connection* const control = connection.get();
    threads_.push_back(
        StartThread([this, control](const std::stop_token& stop) {
          Work(stop, *control);
        }));
  }
}

void IoPool::Submit(Job job) {
  {
    const std::lock_guard lock(mutex_);
    jobs_.push_back(std::move(job));
  }
  job_added_.notify_one();
}

void IoPool::Work(const std::stop_token& stop, S3Connection& control) {
  while (true) {
    Job job;
    {
      std::unique_lock lock(mutex_);
      if (!job_added_.wait(lock, stop, [this] { return !jobs_.empty(); })) {
        return;
      }
      job = std::move(jobs_.front());
      jobs_.pop_front();
    }
    job(control);
  }
}

}  // namespace verbs3
