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
  // Of the last attempt of each request, from its start to its complete answer.
  LatencyHistogram latencies;
  // How many different ones the phase used, in all of its time.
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
  struct Setup {
    // How many objects to use at most.
    size_t capacity = 1;
    size_t object_size = 0;
    // Decides about names and contents.
    uint64_t seed = 0;
    // Of the engine.
    size_t slots = 1;
    double (*clock)() = Now;
  };

  struct Version {
    std::string key;
    // Empty for the current one.
    std::string id;
  };

  BenchSource(const S3Url& url, const Setup& setup);

  // Returns what every key starts with.
  static std::string PrefixOf(const S3Url& url, uint64_t seed);
  std::string prefix() const { return PrefixOf(url_, seed_); }
  std::string KeyOf(size_t object) const;

  // Begins the next phase. Downloads read what the uploads before them wrote.
  // Throws Error if that is nothing.
  void StartPhase(Transfer direction, double warmup, double seconds);
  PhaseCounts Counts() const;

  // These three can be called at any time, from any thread. After Cancel(), all
  // of that is over.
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
  // the server never told. Means nothing as long as versions() is empty: then
  // the bucket doesn't keep any.
  size_t unknown_versions() const;

  // Both ends of an object carry a mark of its own. That is enough to notice a
  // download that delivered nothing or the wrong object, without reading all of
  // it.
  uint64_t MarkOf(size_t object) const {
    return (seed_ ^ object) * 0x9E3779B97F4A7C15ULL;
  }
  static void PutMark(char* data, size_t size, uint64_t mark);
  static bool HasMark(const char* data, size_t size, uint64_t mark);

  bool Next(Task& task, char* buffer) override;
  void AttemptEnded(const Task& task, const S3Response& response) override;
  FinishAction Finish(Task& task, const S3Response& response,
                      char* buffer) override;

 private:
  // The counts of one slot, so that threads don't wait for each other. Each has
  // cache lines of its own.
  struct alignas(64) SlotCounts {
    // Requests that succeeded, in all of the phase.
    uint64_t ended = 0;
    // The same, but only in the measured time.
    uint64_t measured = 0;
    LatencyHistogram latencies;
    // Uploads that succeeded without a version ID, in all phases.
    size_t without_version = 0;
  };

  bool uploads() const { return direction_ == Transfer::kUpload; }
  // Returns how many requests of the phase succeeded.
  uint64_t Ended() const;

  const S3Url url_;
  const size_t capacity_;
  const size_t object_size_;
  const uint64_t seed_;
  double (*const clock_)();

  // These are about the current phase.
  Transfer direction_ = Transfer::kUpload;
  // How many objects it uses at most.
  size_t in_use_ = 0;
  std::atomic<size_t> issued_{0};
  std::vector<SlotCounts> slots_;
  std::atomic<double> start_time_{0};
  std::atomic<double> deadline_{0};

  // These are about all phases.
  //
  // How many objects the last uploads wrote.
  size_t written_ = 0;
  std::atomic<size_t> attempted_{0};
  std::mutex mutex_;
  std::vector<Version> versions_;  // Guarded by mutex_ during a phase.
  std::vector<size_t> in_doubt_;   // Guarded by mutex_ during a phase.
};

}  // namespace verbs3

#endif  // VERBS3_BENCH_SOURCE_H_
