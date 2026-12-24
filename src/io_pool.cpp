// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "io_pool.h"

#include <utility>

#include "thread.h"

IoPool::IoPool(const S3Config& s3, size_t count, const CancelFlag& cancel)
{
    // Before the first thread starts, because an exception couldn't leave a thread
    for(size_t i = 0; i < count; i++) {
        connections.push_back(std::make_unique<S3Conn>(s3, i));
        connections.back()->cancelOn(&cancel);
    }
    threads.reserve(count);
    for(const auto& connection : connections)
        threads.push_back(startThread([this, &control = *connection](const std::stop_token& stop) {
            work(stop, control);
        }));
}

void IoPool::submit(Job job)
{
    {
        const std::lock_guard lock(mutex);
        queue.push_back(std::move(job));
    }
    ready.notify_one();
}

void IoPool::work(const std::stop_token& stop, S3Conn& control)
{
    for(;;) {
        Job job;
        {
            std::unique_lock lock(mutex);
            if(!ready.wait(lock, stop, [this] { return !queue.empty(); }))
                return;
            job = std::move(queue.front());
            queue.pop_front();
        }
        job(control);
    }
}
