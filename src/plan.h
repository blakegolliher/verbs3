// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// How a job is divided into requests, how many of them are in flight, and the
// memory that takes. This is decided here, once, before anything is allocated.
// What the engine allocates and what the user gets to see follow from the plan.
#ifndef VERBS3_PLAN_H_
#define VERBS3_PLAN_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "memory_limits.h"

namespace verbs3 {

inline constexpr int kDefaultThreads = 8;
inline constexpr uint64_t kDiskBlock = 4096;  // alignment of direct disk I/O
inline constexpr uint64_t kMaxParts = 10000;  // of one object. A limit of S3.

// The size of the parts for files of up to `largest_file` bytes: `wanted` in
// whole disk blocks, or more if S3 would not allow that many parts. Throws
// Error if there is none, because an RDMA token can't describe more than 4 GiB
// - 64 KiB.
uint64_t PartSizeFor(uint64_t wanted, uint64_t largest_file);

// 1 for an empty file, because that takes a request too
uint32_t PartCount(uint64_t file_size, uint64_t part_size);

struct Job {
  uint64_t request_size = 0;       // the most payload of a single request
  uint64_t requests = UINT64_MAX;  // in all; UINT64_MAX: without an end
  // The most that the user wants. 0: chosen here, depending on the job and the
  // limits.
  int threads = 0;
  int concurrency = 0;  // requests in flight per thread
  // How often every buffer is registered: once per NIC, and 0 times for TCP.
  // Every registration counts as locked memory of its own, even though all are
  // for the same memory.
  size_t registrations = 0;
};

struct BufferPlan {
  int threads = 1;
  int concurrency = 1;
  uint64_t request_size = 0;
  // Empty, or the reason why this is less than what would be fastest
  std::string limit;

  // requests in flight, each with a buffer
  size_t slots() const {
    return static_cast<size_t>(threads) * static_cast<size_t>(concurrency);
  }
  // more than the request, because it is made of whole huge pages
  size_t BufferSize() const;
  uint64_t Bytes() const {
    return slots() * static_cast<uint64_t>(BufferSize());
  }
};

// Returns a plan that fits into the limits. What the user chose stays, or if
// that doesn't fit, this throws Error. The rest gets smaller until it fits.
//
// A small job gets less, also of what the user chose: never more threads than
// requests, and per thread only as many requests as it takes to have all of
// them in flight. Every thread gets the same number of buffers. So if the
// requests can't be divided evenly, some buffers stay unused, but always fewer
// than there are threads.
//
// If possible, there is room for one more buffer per thread. A failed RDMA
// request needs it for its next attempt, because its old buffer ends only after
// the new one is registered. Without that room, such a retry can fail.
BufferPlan PlanBuffers(const Job& job, const MemoryLimits& limits);

}  // namespace verbs3

#endif  // VERBS3_PLAN_H_
