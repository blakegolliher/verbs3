// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "plan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

#include "buffer.h"
#include "file.h"
#include "memory_limits.h"
#include "protocol.h"
#include "util.h"

namespace verbs3 {
namespace {

// The queues of a NIC are locked memory, too: a few pages. This is an estimate
// with some room.
constexpr uint64_t kNicQueueBytes = 64 * kKib;

// Measured: about 4 GiB in flight fill a 200 Gb/s link, and fewer than 64
// requests don't.
constexpr uint64_t kFastestBytesInFlight = 4096 * kMib;
constexpr uint64_t kLeastConcurrency = 8;
constexpr uint64_t kMostConcurrency = 32;

uint64_t DivideRoundingUp(uint64_t dividend, uint64_t divisor) {
  return dividend / divisor + (dividend % divisor == 0 ? 0 : 1);
}

// Returns the size of a buffer for requests of this size.
uint64_t BufferSizeFor(uint64_t request_size) {
  return RoundUp(std::max<uint64_t>(request_size, 1), kHugePageSize);
}

// How many buffers fit.
struct Room {
  // Into 90% of the memory. The rest is for everything that isn't a buffer.
  uint64_t in_memory = UINT64_MAX;
  // Into half of it. verbs3 doesn't take more on its own, because other
  // programs may need the memory a moment later.
  uint64_t in_half_of_memory = UINT64_MAX;
  uint64_t in_locked_memory = UINT64_MAX;

  // Returns how many are possible at all.
  uint64_t AtMost() const { return std::min(in_memory, in_locked_memory); }
};

Room RoomFor(const BufferDemand& demand, const MemoryLimits& limits) {
  const uint64_t size = BufferSizeFor(demand.request_size);
  Room room;
  room.in_memory = limits.available / 10 * 9 / size;
  room.in_half_of_memory = limits.available / 2 / size;
  if (demand.registrations > 0 && limits.lockable != UINT64_MAX) {
    const uint64_t queues =
        std::min(limits.lockable, demand.registrations * kNicQueueBytes);
    room.in_locked_memory =
        (limits.lockable - queues) /
        (demand.registrations * TransferBuffer::RegisteredBytes(size));
  }
  return room;
}

// Returns how many requests each thread has in flight if nothing limits it.
uint64_t FastestConcurrency(const BufferDemand& demand, uint64_t threads) {
  const uint64_t bytes_per_round =
      threads * std::max<uint64_t>(demand.request_size, 1);
  return std::clamp(kFastestBytesInFlight / bytes_per_round, kLeastConcurrency,
                    kMostConcurrency);
}

// Returns how many requests each thread has in flight. That is what the user
// chose, even if there is no room for it, or else what fits.
int ConcurrencyFor(const BufferDemand& demand, uint64_t threads,
                   const Room& room) {
  uint64_t concurrency = static_cast<uint64_t>(demand.concurrency);
  if (demand.concurrency == 0) {
    // One of those that fit is for the replacement of another.
    const uint64_t with_replacement =
        std::max<uint64_t>(room.AtMost() / threads, 2) - 1;
    concurrency =
        std::min({FastestConcurrency(demand, threads),
                  room.in_half_of_memory / threads, with_replacement});
  }
  const uint64_t useful =
      DivideRoundingUp(std::max<uint64_t>(demand.requests, 1), threads);
  return static_cast<int>(std::max<uint64_t>(1, std::min(concurrency, useful)));
}

// Returns this limit in words.
std::string LockLimit(const MemoryLimits& limits) {
  return "`ulimit -l` allows only " + HumanBytes(limits.lockable) +
         " of locked memory";
}

// Returns this limit in words.
std::string MemoryLimit(const MemoryLimits& limits) {
  return "only " + HumanBytes(limits.available) + " of memory is available";
}

// Returns the error for a plan that has no room.
Error NoRoomError(const BufferPlan& plan, const BufferDemand& demand,
                  const Room& room, const MemoryLimits& limits) {
  const std::string buffers =
      StrFormat("%zu buffers (threads x concurrency) of ", plan.slots()) +
      HumanBytes(plan.BufferSize());
  const std::string hint =
      ".\nUse fewer --threads, less --concurrency or a smaller --part-size.";
  if (plan.slots() > room.in_memory) {
    return Error(buffers + " need " + HumanBytes(plan.Bytes()) + ", but " +
                 MemoryLimit(limits) + hint);
  }
  return Error(buffers +
               StrFormat(", registered with %zu NIC%s, need ",
                         demand.registrations,
                         demand.registrations == 1 ? "" : "s") +
               HumanBytes(plan.Bytes() * demand.registrations) +
               " of locked memory, and " +
               HumanBytes(demand.registrations * kNicQueueBytes) +
               " for queues, but " + LockLimit(limits) + hint);
}

}  // namespace

uint64_t PartSizeFor(uint64_t wanted, uint64_t largest_file) {
  if (wanted > kMaxTokenBytes) {
    throw Error(std::string("--part-size can be at most ") +
                kMaxTokenBytesText);
  }
  const uint64_t part = RoundUp(std::max<uint64_t>(wanted, 1), kDiskBlock);
  const uint64_t least = DivideRoundingUp(largest_file, kMaxParts);
  if (least <= part) {
    return part;
  }
  if (least > kMaxTokenBytes) {
    throw Error("a file is too large: with " + std::to_string(kMaxParts) +
                " parts, each would be larger than " + kMaxTokenBytesText);
  }
  return std::min<uint64_t>(RoundUp(least, kMib), kMaxTokenBytes);
}

uint32_t PartCount(uint64_t file_size, uint64_t part_size) {
  return static_cast<uint32_t>(
      std::max<uint64_t>(1, DivideRoundingUp(file_size, part_size)));
}

size_t BufferPlan::BufferSize() const { return BufferSizeFor(request_size); }

BufferPlan PlanBuffers(const BufferDemand& demand, const MemoryLimits& limits) {
  if (demand.request_size > kMaxTokenBytes) {
    throw Error(std::string("a request can carry at most ") +
                kMaxTokenBytesText);
  }
  const Room room = RoomFor(demand, limits);
  const uint64_t most_threads =
      std::min(static_cast<uint64_t>(demand.threads == 0 ? kDefaultThreads
                                                         : demand.threads),
               std::max<uint64_t>(demand.requests, 1));
  const uint64_t least_threads = demand.threads == 0 ? 1 : most_threads;

  BufferPlan plan;
  plan.request_size = demand.request_size;
  for (uint64_t threads = most_threads; threads >= least_threads; --threads) {
    plan.threads = static_cast<int>(threads);
    plan.concurrency = ConcurrencyFor(demand, threads, room);
    const uint64_t with_replacements = plan.slots() + threads;
    if (with_replacements <= room.AtMost()) {
      break;
    }
  }
  if (plan.slots() > room.AtMost()) {
    throw NoRoomError(plan, demand, room, limits);
  }

  const uint64_t fastest_slots =
      most_threads *
      static_cast<uint64_t>(ConcurrencyFor(demand, most_threads, Room()));
  if (plan.slots() < fastest_slots) {
    plan.limit = room.in_locked_memory < room.in_half_of_memory
                     ? LockLimit(limits)
                     : MemoryLimit(limits);
  }
  return plan;
}

}  // namespace verbs3
