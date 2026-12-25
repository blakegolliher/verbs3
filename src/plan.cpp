// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "plan.h"

#include <algorithm>

#include "buffer.h"
#include "protocol.h"
#include "util.h"

namespace verbs3 {

// The queues of a NIC are locked memory too: a few pages. This is an estimate
// with some room.
static constexpr uint64_t kNicQueueBytes = 64 * 1024;

static uint64_t DivideUp(uint64_t a, uint64_t b) {
  return a / b + (a % b != 0);
}

uint64_t PartSizeFor(uint64_t wanted, uint64_t largest_file) {
  if (wanted > kMaxTokenBytes) {
    throw Error("--part-size can be at most 4 GiB - 64 KiB");
  }
  const uint64_t part = RoundUp(std::max<uint64_t>(wanted, 1), kDiskBlock);
  const uint64_t least = DivideUp(largest_file, kMaxParts);
  if (least <= part) {
    return part;
  }
  if (least > kMaxTokenBytes) {
    throw Error("a file is too large: with " + std::to_string(kMaxParts) +
                " parts, each would be larger than 4 GiB - 64 KiB");
  }
  return std::min<uint64_t>(RoundUp(least, kMib), kMaxTokenBytes);
}

uint32_t PartCount(uint64_t file_size, uint64_t part_size) {
  return static_cast<uint32_t>(
      std::max<uint64_t>(1, DivideUp(file_size, part_size)));
}

MemoryLimits CurrentMemoryLimits() {
  return {AvailableMemory(), LockableMemory()};
}

static size_t BufferSizeFor(uint64_t request_size) {
  return RoundUp(std::max<uint64_t>(request_size, 1), kHugePage);
}

size_t BufferPlan::BufferSize() const { return BufferSizeFor(request_size); }

namespace {

// How many buffers fit
struct Room {
  uint64_t in_memory, in_half_of_memory, in_locked_memory;
  uint64_t AtMost() const { return std::min(in_memory, in_locked_memory); }
};

Room RoomFor(const Job& job, const MemoryLimits& limits) {
  const uint64_t size = BufferSizeFor(job.request_size);
  Room room{limits.available / 10 * 9 / size, limits.available / 2 / size,
            UINT64_MAX};
  if (job.registrations && limits.lockable != UINT64_MAX) {
    const uint64_t queues =
        std::min(limits.lockable, job.registrations * kNicQueueBytes);
    room.in_locked_memory =
        (limits.lockable - queues) /
        (job.registrations * TransferBuffer::RegisteredBytes(size));
  }
  return room;
}

int FastestConcurrency(const Job& job, int threads) {
  // Measured: about 4 GiB in flight fills a 200 Gb/s link, and fewer than 64
  // requests don't.
  const uint64_t bytes_of_threads =
      static_cast<uint64_t>(threads) * std::max<uint64_t>(job.request_size, 1);
  return static_cast<int>(
      std::clamp<uint64_t>(4096 * kMib / bytes_of_threads, 8, 32));
}

int ConcurrencyFor(const Job& job, int threads, const Room& room) {
  uint64_t requests = static_cast<uint64_t>(job.concurrency);
  if (!job.concurrency) {
    // without the one that is extra
    const uint64_t spared = std::max<uint64_t>(room.AtMost() / threads, 2) - 1;
    requests =
        std::min({static_cast<uint64_t>(FastestConcurrency(job, threads)),
                  room.in_half_of_memory / threads, spared});
  }
  const uint64_t useful =
      DivideUp(std::max<uint64_t>(job.requests, 1), threads);
  return static_cast<int>(std::max<uint64_t>(1, std::min(requests, useful)));
}

std::string LockLimit(const MemoryLimits& limits) {
  return "`ulimit -l` allows only " + HumanBytes(limits.lockable) +
         " of locked memory";
}

std::string MemoryLimit(const MemoryLimits& limits) {
  return "only " + HumanBytes(limits.available) + " of memory is available";
}

[[noreturn]] void Refuse(const BufferPlan& plan, const Job& job,
                         const Room& room, const MemoryLimits& limits) {
  const std::string buffers =
      StrFormat("%zu buffers (threads x concurrency) of ", plan.slots()) +
      HumanBytes(plan.BufferSize());
  const std::string hint =
      ".\nUse fewer --threads, less --concurrency or a smaller --part-size.";
  if (plan.slots() > room.in_memory) {
    throw Error(buffers + " need " + HumanBytes(plan.Bytes()) + ", but " +
                MemoryLimit(limits) + hint);
  }
  throw Error(buffers +
              StrFormat(", registered with %zu NIC%s, need ", job.registrations,
                        job.registrations == 1 ? "" : "s") +
              HumanBytes(plan.Bytes() * job.registrations) +
              " of locked memory, but " + LockLimit(limits) + hint);
}

}  // namespace

BufferPlan PlanBuffers(const Job& job, const MemoryLimits& limits) {
  if (job.request_size > kMaxTokenBytes) {
    throw Error("a request can carry at most 4 GiB - 64 KiB");
  }
  const Room room = RoomFor(job, limits);
  const int most_threads = static_cast<int>(
      std::min<uint64_t>(job.threads ? job.threads : kDefaultThreads,
                         std::max<uint64_t>(job.requests, 1)));
  const int least_threads = job.threads ? most_threads : 1;

  BufferPlan plan;
  plan.request_size = job.request_size;
  for (plan.threads = most_threads;; plan.threads--) {
    plan.concurrency = ConcurrencyFor(job, plan.threads, room);
    const size_t with_replacements =
        plan.slots() + static_cast<size_t>(plan.threads);
    if (with_replacements <= room.AtMost() || plan.threads == least_threads) {
      break;
    }
  }
  if (plan.slots() > room.AtMost()) {
    Refuse(plan, job, room, limits);
  }

  const Room unlimited{UINT64_MAX, UINT64_MAX, UINT64_MAX};
  if (plan.slots() <
      static_cast<size_t>(most_threads) *
          static_cast<size_t>(ConcurrencyFor(job, most_threads, unlimited))) {
    plan.limit = room.in_locked_memory < room.in_half_of_memory
                     ? LockLimit(limits)
                     : MemoryLimit(limits);
  }
  return plan;
}

}  // namespace verbs3
