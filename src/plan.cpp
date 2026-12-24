// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "plan.h"

#include <algorithm>

#include "buffer.h"
#include "protocol.h"
#include "util.h"

// The queues of a NIC are locked memory too: a few pages. This is an estimate with some room.
static constexpr uint64_t NIC_QUEUE_BYTES = 64 * 1024;

static uint64_t divideUp(uint64_t a, uint64_t b)
{
    return a / b + (a % b != 0);
}

uint64_t partSizeFor(uint64_t wanted, uint64_t largestFile)
{
    if(wanted > MAX_TOKEN_BYTES)
        throw Error("--part-size can be at most 4 GiB - 64 KiB");
    const uint64_t part = roundUp(std::max<uint64_t>(wanted, 1), DISK_BLOCK);
    const uint64_t least = divideUp(largestFile, MAX_PARTS);
    if(least <= part)
        return part;
    if(least > MAX_TOKEN_BYTES)
        throw Error("a file is too large: with " + std::to_string(MAX_PARTS) +
            " parts, each would be larger than 4 GiB - 64 KiB");
    return std::min<uint64_t>(roundUp(least, MIB), MAX_TOKEN_BYTES);
}

uint32_t partCount(uint64_t fileSize, uint64_t partSize)
{
    return uint32_t(std::max<uint64_t>(1, divideUp(fileSize, partSize)));
}

MemoryLimits currentMemoryLimits()
{
    return {availableMemory(), lockableMemory()};
}

static size_t bufferSizeFor(uint64_t requestSize)
{
    return roundUp(std::max<uint64_t>(requestSize, 1), HUGE_PAGE);
}

size_t BufferPlan::bufferSize() const
{
    return bufferSizeFor(requestSize);
}

namespace {

// How many buffers fit
struct Room {
    uint64_t inMemory, inHalfOfMemory, inLockedMemory;
    uint64_t atMost() const { return std::min(inMemory, inLockedMemory); }
};

Room roomFor(const Job& job, const MemoryLimits& limits)
{
    const uint64_t size = bufferSizeFor(job.requestSize);
    Room room{limits.available / 10 * 9 / size, limits.available / 2 / size, UINT64_MAX};
    if(job.registrations && limits.lockable != UINT64_MAX) {
        const uint64_t queues = std::min(limits.lockable, job.registrations * NIC_QUEUE_BYTES);
        room.inLockedMemory = (limits.lockable - queues) / (job.registrations * TransferBuffer::registeredBytes(size));
    }
    return room;
}

int fastestConcurrency(const Job& job, int threads)
{
    // Measured: about 4 GiB in flight fills a 200 Gb/s link, and fewer than 64 requests don't.
    const uint64_t bytesOfThreads = uint64_t(threads) * std::max<uint64_t>(job.requestSize, 1);
    return int(std::clamp<uint64_t>(4096 * MIB / bytesOfThreads, 8, 32));
}

int concurrencyFor(const Job& job, int threads, const Room& room)
{
    uint64_t requests = uint64_t(job.concurrency);
    if(!job.concurrency) {
        const uint64_t spared = std::max<uint64_t>(room.atMost() / threads, 2) - 1; // without the one that is extra
        requests = std::min({uint64_t(fastestConcurrency(job, threads)), room.inHalfOfMemory / threads, spared});
    }
    const uint64_t useful = divideUp(std::max<uint64_t>(job.requests, 1), threads);
    return int(std::max<uint64_t>(1, std::min(requests, useful)));
}

std::string lockLimit(const MemoryLimits& limits)
{
    return "`ulimit -l` allows only " + humanBytes(limits.lockable) + " of locked memory";
}

std::string memoryLimit(const MemoryLimits& limits)
{
    return "only " + humanBytes(limits.available) + " of memory is available";
}

[[noreturn]] void refuse(const BufferPlan& plan, const Job& job, const Room& room, const MemoryLimits& limits)
{
    const std::string buffers = strFormat("%zu buffers (threads x concurrency) of ", plan.slots()) +
        humanBytes(plan.bufferSize());
    const std::string hint = ".\nUse fewer --threads, less --concurrency or a smaller --part-size.";
    if(plan.slots() > room.inMemory)
        throw Error(buffers + " need " + humanBytes(plan.bytes()) + ", but " + memoryLimit(limits) + hint);
    throw Error(buffers + strFormat(", registered with %zu NIC%s, need ", job.registrations,
        job.registrations == 1 ? "" : "s") + humanBytes(plan.bytes() * job.registrations) + " of locked memory, but " +
        lockLimit(limits) + hint);
}

} // namespace

BufferPlan planBuffers(const Job& job, const MemoryLimits& limits)
{
    if(job.requestSize > MAX_TOKEN_BYTES)
        throw Error("a request can carry at most 4 GiB - 64 KiB");
    const Room room = roomFor(job, limits);
    const int mostThreads = int(std::min<uint64_t>(job.threads ? job.threads : DEFAULT_THREADS,
        std::max<uint64_t>(job.requests, 1)));
    const int leastThreads = job.threads ? mostThreads : 1;

    BufferPlan plan;
    plan.requestSize = job.requestSize;
    for(plan.threads = mostThreads;; plan.threads--) {
        plan.concurrency = concurrencyFor(job, plan.threads, room);
        const size_t withReplacements = plan.slots() + size_t(plan.threads);
        if(withReplacements <= room.atMost() || plan.threads == leastThreads)
            break;
    }
    if(plan.slots() > room.atMost())
        refuse(plan, job, room, limits);

    const Room unlimited{UINT64_MAX, UINT64_MAX, UINT64_MAX};
    if(plan.slots() < size_t(mostThreads) * size_t(concurrencyFor(job, mostThreads, unlimited)))
        plan.limit = room.inLockedMemory < room.inHalfOfMemory ? lockLimit(limits) : memoryLimit(limits);
    return plan;
}
