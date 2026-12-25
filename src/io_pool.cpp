// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "io_pool.h"

#include <utility>

#include "thread.h"

namespace verbs3 {

IoPool::IoPool(const S3Config& s3, size_t count, const CancelFlag& cancel)
{
    // Before the first thread starts, because an exception couldn't leave a thread
    for(size_t i = 0; i < count; i++) {
        connections_.push_back(std::make_unique<S3Conn>(s3, i));
        connections_.back()->CancelOn(&cancel);
    }
    threads_.reserve(count);
    for(const auto& connection : connections_)
        threads_.push_back(StartThread([this, &control = *connection](const std::stop_token& stop) {
            Work(stop, control);
        }));
}

void IoPool::Submit(Job job)
{
    {
        const std::lock_guard lock(mutex_);
        queue_.push_back(std::move(job));
    }
    ready_.notify_one();
}

void IoPool::Work(const std::stop_token& stop, S3Conn& control)
{
    for(;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            if(!ready_.wait(lock, stop, [this] { return !queue_.empty(); }))
                return;
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        job(control);
    }
}

} // namespace verbs3
