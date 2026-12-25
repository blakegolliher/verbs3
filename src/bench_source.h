// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_BENCH_SOURCE_H_
#define VERBS3_BENCH_SOURCE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "engine.h"
#include "latency_histogram.h"
#include "s3_url.h"
#include "util.h"

namespace verbs3 {

// What was measured in one phase. Only requests that ended in the measured time
// count, for everything here but `objects`.
struct PhaseCounts {
  uint64_t requests = 0;
  uint64_t bytes = 0;
  // of the last attempt of each request, from its start to its complete reply
  LatencyHistogram latencies;
  size_t objects = 0;  // different ones that the phase used, in all of its time
};

// The requests of a benchmark. It has phases, which only upload or only
// download, for a given time. A phase warms up first, and then measures from
// start_time() to right before deadline(). Nothing begins at the deadline or
// later, and what is still under way then doesn't count.
class BenchSource : public Source {
 public:
  struct Setup {
    size_t capacity = 1;  // most objects to use
    size_t object_size = 0;
    uint64_t seed = 0;  // decides about names and contents
    size_t slots = 1;   // of the engine
    double (*clock)() = Now;
  };
  BenchSource(const S3Url& url, const Setup& setup);

  // Not while a phase runs. Downloads read what the uploads before them wrote.
  // Throws Error if that is nothing.
  void StartPhase(bool put, double warmup, double seconds);
  PhaseCounts Counts() const;  // not while a phase runs

  // From any thread. After Cancel() all of that is over.
  double start_time() const { return start_; }
  double deadline() const { return deadline_; }
  void Cancel() {
    start_ = 0;
    deadline_ = 0;
  }

  // Objects are used in order, again and again. All that may exist in the
  // bucket are the first attempted() ones, no matter in which phase. That
  // includes uploads that failed or got no answer.
  size_t attempted() const { return attempted_; }
  // Those of them that may still appear, because the run ended before their
  // upload had a clear result. Not while a phase runs.
  const std::vector<size_t>& in_doubt() const { return in_doubt_; }
  std::string prefix() const;
  std::string KeyOf(size_t object) const;

  // Versions that uploads created, although the bucket shouldn't keep any. Not
  // while a phase runs.
  struct Version {
    std::string key, id;
  };
  const std::vector<Version>& versions() const { return versions_; }

  // Both ends of an object carry a mark of its own. That is enough to notice a
  // download that delivered nothing or the wrong object, without reading all of
  // it.
  uint64_t MarkOf(size_t object) const {
    return (seed_ ^ object) * 0x9E3779B97F4A7C15ull;
  }
  static void Mark(char* data, size_t size, uint64_t value);

  bool Next(Task& t, char* buf) override;
  FinishAction Finish(Task& t, const S3Response& r, char* buf) override;
  void Abandoned(const Task& t) override;

 private:
  // of one slot, so that threads don't wait for each other
  struct alignas(64) SlotCounts {
    uint64_t ended = 0;     // successfully, in all of the phase
    uint64_t measured = 0;  // the same, in the measured time
    LatencyHistogram latencies;
  };

  uint64_t Ended() const;
  void Remember(const std::string& key, const std::string& version);

  const S3Url url_;
  const size_t capacity_, size_;
  const uint64_t seed_;
  double (*const clock_)();

  // Of the current phase
  bool put_ = true;
  size_t in_use_ = 0;  // it uses this many objects at most
  std::atomic<size_t> issued_{0};
  std::vector<SlotCounts> slots_;
  std::atomic<double> start_{0}, deadline_{0};

  // Of all phases
  size_t written_ = 0;  // by the last uploads
  std::atomic<size_t> attempted_{0};
  std::mutex mutex_;
  std::vector<Version> versions_;  // guarded by mutex_, like the next one
  std::vector<size_t> in_doubt_;
};

}  // namespace verbs3

#endif  // VERBS3_BENCH_SOURCE_H_
