// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The requests of a benchmark, and what is counted of them.
#ifndef VERBS3_BENCH_SOURCE_H_
#define VERBS3_BENCH_SOURCE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "latency_histogram.h"
#include "s3_message.h"
#include "s3_url.h"
#include "source.h"
#include "util.h"

namespace verbs3 {

// What was measured in one phase. Only requests that ended in the measured time
// count, for everything here but `objects`.
struct PhaseCounts {
  uint64_t requests = 0;
  uint64_t bytes = 0;
  // The time that the last attempt of each request took, from its start to its
  // complete answer.
  LatencyHistogram latencies;
  // How many different objects the phase used, in all of its time.
  size_t objects = 0;
};

// A benchmark has phases, which only upload or only download, for a given time.
// A phase warms up first, and then measures from start_time() to right before
// deadline(). Nothing begins at the deadline or later, and what is still under
// way then doesn't count.
//
// Call the functions that don't belong to Source only between phases, unless
// they say something else.
class BenchSource : public Source {
 public:
  // What a benchmark needs to know from the start.
  struct Setup {
    // How many objects to use at most.
    size_t capacity = 1;
    size_t object_size = 0;
    // Makes the names and contents of the objects differ from those of other
    // benchmarks.
    uint64_t seed = 0;
    // How many request slots the engine has.
    size_t slot_count = 1;
    // Returns the time in seconds. Tests have a clock of their own.
    double (*clock)() = Now;
  };

  // One version of an object.
  struct Version {
    std::string key;
    // Empty for the current one.
    std::string id;
  };

  BenchSource(const S3Url& url, const Setup& setup);
  BenchSource(const BenchSource&) = delete;
  BenchSource& operator=(const BenchSource&) = delete;

  // Returns what every key starts with, for a benchmark with this seed.
  static std::string PrefixOf(const S3Url& url, uint64_t seed);
  // Returns what every key of this benchmark starts with.
  std::string prefix() const { return PrefixOf(url_, seed_); }
  // Returns the key of the object with this index.
  std::string KeyOf(size_t object) const;

  // Begins the next phase. Its measured time begins after `warmup_seconds`, and
  // takes `measured_seconds`. Downloads read what the uploads before them
  // wrote. Throws Error if that is nothing, or if an upload of the phase before
  // didn't succeed.
  void StartPhase(Direction direction, double warmup_seconds,
                  double measured_seconds);
  // Returns what was measured in the last phase.
  PhaseCounts Counts() const;

  // These three can be called at any time, from any thread. After Cancel(),
  // both times are in the past.
  double start_time() const { return start_time_; }
  double deadline() const { return deadline_; }
  void Cancel() {
    start_time_ = 0;
    deadline_ = 0;
  }

  // Objects are used in order, again and again. All that may exist in the
  // bucket are the first attempted() ones, no matter in which phase. That
  // includes uploads that failed or got no answer.
  size_t attempted() const { return attempted_; }
  // Returns the objects of all upload attempts that nobody knows the outcome
  // of, even if a later attempt succeeded. The server may still be at work on
  // them, so they may appear again after they are deleted. An object with
  // several such attempts is there several times.
  const std::vector<size_t>& in_doubt() const { return in_doubt_; }

  // Returns the versions that upload attempts created, although the bucket
  // shouldn't keep any.
  const std::vector<Version>& versions() const { return versions_; }
  // Returns how many more upload attempts can have created a version, whose ID
  // the server never told. There are none if versions() is empty, because then
  // the bucket doesn't keep any.
  size_t unknown_versions() const;

  // Both ends of an object carry a mark of its own. That is enough to notice a
  // download that delivered nothing or the wrong object, without reading all of
  // it.
  uint64_t MarkOf(size_t object) const { return SpreadBits(seed_ ^ object); }
  // Puts the mark at both ends. There must be space for at least one.
  static void PutMark(char* data, size_t size, uint64_t mark);

  bool Next(Task& task, char* buffer) override;
  void AttemptEnded(const Task& task, const S3Response& response) override;
  FinishAction Finish(Task& task, const S3Response& response,
                      char* buffer) override;

 private:
  static constexpr size_t kCacheLineSize = 64;

  // What one slot counts during a phase. StartPhase() begins it anew.
  struct SlotPhaseCounts {
    // Requests that succeeded, in all of the phase.
    uint64_t succeeded = 0;
    // The same, but only in the measured time.
    uint64_t measured = 0;
    LatencyHistogram latencies;
  };

  // What one slot counts, so that threads don't wait for each other. Each has
  // cache lines of its own.
  struct alignas(kCacheLineSize) SlotCounts {
    SlotPhaseCounts phase;
    // Uploads that succeeded without a version ID, in all phases.
    size_t uploads_without_version = 0;
  };

  // Returns true if the current phase uploads.
  bool IsUpload() const { return direction_ == Direction::kUpload; }
  // Returns true if the mark is at both ends.
  static bool HasMark(const char* data, size_t size, uint64_t mark);
  // Returns why this successful request didn't move its object, for the user,
  // or an empty string.
  std::string DataProblem(const Task& task, const S3Response& response,
                          const char* buffer) const;
  // Returns how many requests of the phase succeeded.
  uint64_t Succeeded() const;

  const S3Url url_;
  const size_t capacity_;
  const size_t object_size_;
  const uint64_t seed_;
  double (*const clock_)();

  // By the index of the slot. Each has a part for the phase and one for all.
  std::vector<SlotCounts> counts_;

  // ---- The current phase ----

  Direction direction_ = Direction::kUpload;
  // How many objects it uses at most.
  size_t in_use_ = 0;
  // How many requests it has started.
  std::atomic<size_t> issued_{0};
  std::atomic<double> start_time_{0};
  std::atomic<double> deadline_{0};

  // ---- All phases ----

  // How many objects the last uploads wrote.
  size_t written_ = 0;
  std::atomic<size_t> attempted_{0};
  std::mutex mutex_;
  std::vector<Version> versions_;  // Guarded by mutex_ during a phase.
  std::vector<size_t> in_doubt_;   // Guarded by mutex_ during a phase.
};

}  // namespace verbs3

#endif  // VERBS3_BENCH_SOURCE_H_
