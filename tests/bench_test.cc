// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What a benchmark reads, writes, counts and says, with a clock that the tests
// set.  W16.01-W16.04
#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "bench_report.h"
#include "bench_source.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr size_t kSize = 4096;
constexpr double kWarmup = 3;
constexpr double kDuration = 10;

double fake_time = 0;
double FakeNow() { return fake_time; }

// A benchmark without an engine: the test decides when requests begin and end.
class Bench {
 public:
  explicit Bench(size_t capacity) : source({"bucket", "x/"}, Set(capacity)) {
    fake_time = 100;
  }

  void Start(bool put) { source.StartPhase(put, kWarmup, kDuration); }
  // The time in the phase: 0 is its start, 3 the start of the measurement.
  void At(double seconds) {
    fake_time = source.start_time() - kWarmup + seconds;
  }

  // Begins a request and returns the number of its object, or -1.
  int Begin(size_t slot = 0) {
    tasks_[slot] = {};
    tasks_[slot].slot = slot;
    if (!source.Next(tasks_[slot], buffers_[slot].data())) {
      return -1;
    }
    return static_cast<int>(tasks_[slot].item);
  }
  // Ends an attempt of the request. By default it got no answer.
  void EndAttempt(size_t slot, int status = 0,
                  const std::string& version = "") {
    S3Response response;
    response.status = status;
    if (!version.empty()) {
      response.headers["x-amz-version-id"] = version;
    }
    source.AttemptEnded(tasks_[slot], response);
  }
  void End(size_t slot = 0, double latency = 0.001) {
    if (tasks_[slot].req.method == "GET") {
      // What the server would deliver is what was uploaded.
      BenchSource::Mark(buffers_[slot].data(), kSize,
                        source.MarkOf(tasks_[slot].item));
    }
    S3Response response;
    response.status = 200;
    response.seconds = latency;
    source.AttemptEnded(tasks_[slot], response);
    source.Finish(tasks_[slot], response, buffers_[slot].data());
  }
  std::vector<int> BeginAndEnd(int count) {
    std::vector<int> objects;
    for (int i = 0; i < count; ++i) {
      objects.push_back(Begin());
      if (objects.back() >= 0) {
        End();
      }
    }
    return objects;
  }
  char* buffer(size_t slot) { return buffers_[slot].data(); }
  const Task& task(size_t slot) const { return tasks_[slot]; }

  BenchSource source;

 private:
  static BenchSource::Setup Set(size_t capacity) {
    BenchSource::Setup setup;
    setup.capacity = capacity;
    setup.object_size = kSize;
    setup.seed = 1;
    setup.slots = 4;
    setup.clock = FakeNow;
    return setup;
  }

  std::array<std::array<char, kSize>, 4> buffers_{};
  std::array<Task, 4> tasks_;
};

// ---- Which objects ----

TEST(EveryPhaseStartsWithTheWholeWorkingSet) {
  Bench bench(8);
  bench.Start(true);
  EXPECT(bench.BeginAndEnd(2) == (std::vector<int>{0, 1}));
  bench.Start(false);  // reads only what was written
  EXPECT(bench.BeginAndEnd(4) == (std::vector<int>{0, 1, 0, 1}));
  bench.Start(true);
  EXPECT(bench.BeginAndEnd(10) ==
         (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 0, 1}));
  bench.Start(false);
  EXPECT(bench.BeginAndEnd(9) == (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 0}));
}

TEST(DownloadsReadWhatTheUploadsBeforeThemWrote) {
  Bench bench(8);
  bench.Start(true);
  bench.BeginAndEnd(5);
  bench.Start(true);
  bench.BeginAndEnd(3);
  bench.Start(false);
  EXPECT(bench.BeginAndEnd(4) == (std::vector<int>{0, 1, 2, 0}));
  // But all that was ever written has to be deleted.
  EXPECT_EQ(bench.source.attempted(), 5u);
}

TEST(NothingToReadIsAnErrorAndNoDivisionByZero) {
  Bench bench(8);
  EXPECT_ERROR(bench.Start(false), "nothing to read");
  bench.Start(true);
  bench.At(kWarmup + kDuration);
  EXPECT_EQ(bench.Begin(), -1);
  EXPECT_ERROR(bench.Start(false), "nothing to read");
}

TEST(UnansweredUploadsAreNotReadButDeleted) {
  Bench bench(8);
  bench.Start(true);
  bench.Begin(0);
  bench.End(0);
  bench.Begin(1);  // never ends
  bench.EndAttempt(1);
  EXPECT_EQ(bench.source.attempted(), 2u);
  EXPECT(bench.source.in_doubt() == std::vector<size_t>{1});
  EXPECT_ERROR(bench.Start(false), "not all uploads ended");
}

// R5: a later success says nothing about the attempts before it. Each of them
// can have created a version, and nobody knows its ID.
TEST(EveryUploadAttemptCounts) {
  Bench bench(8);
  bench.Start(true);
  bench.Begin(0);
  bench.EndAttempt(0);
  bench.EndAttempt(0, 504);
  bench.EndAttempt(0, 503);  // refused, so there is no version
  bench.EndAttempt(0, 200, "v1");
  bench.Begin(1);
  bench.EndAttempt(1, 403);
  bench.Begin(2);
  bench.EndAttempt(2);
  bench.Begin(3);
  bench.End(3);  // successful, but without an ID
  EXPECT(bench.source.in_doubt() == (std::vector<size_t>{0, 0, 2}));
  EXPECT_EQ(bench.source.unknown_versions(), 4u);
  EXPECT_EQ(bench.source.versions().size(), 1u);
  EXPECT_EQ(bench.source.versions()[0].key, bench.source.KeyOf(0));
  EXPECT_EQ(bench.source.versions()[0].id, "v1");
}

TEST(DownloadsCreateNothing) {
  Bench bench(1);
  bench.Start(true);
  bench.BeginAndEnd(1);
  bench.Start(false);
  bench.Begin(0);
  bench.EndAttempt(0);
  bench.EndAttempt(0, 200, "v1");  // The version that it read.
  EXPECT(bench.source.in_doubt().empty());
  EXPECT(bench.source.versions().empty());
}

TEST(ReusedObjectsKeepTheirContents) {
  Bench bench(1);  // so both uploads are for the same object, at the same time
  bench.Start(true);
  EXPECT_EQ(bench.Begin(0), 0);
  EXPECT_EQ(bench.Begin(1), 0);
  EXPECT(std::equal(bench.buffer(0), bench.buffer(0) + kSize, bench.buffer(1)));
  bench.End(0);
  bench.End(1);
  EXPECT_EQ(bench.source.attempted(), 1u);
}

TEST(WrongDataIsReportedForWhatItIs) {
  Bench bench(2);
  bench.Start(true);
  bench.Begin();
  bench.buffer(0)[0] ^= 1;
  S3Response response;
  response.status = 200;
  EXPECT_ERROR(bench.source.Finish(const_cast<Task&>(bench.task(0)), response,
                                   bench.buffer(0)),
               "changed during the upload");
  Bench other(2);
  other.Start(true);
  other.BeginAndEnd(2);
  other.Start(false);
  other.Begin();  // the buffer now holds something that nobody uploaded
  EXPECT_ERROR(other.source.Finish(const_cast<Task&>(other.task(0)), response,
                                   other.buffer(0)),
               "GET s3://bucket/x/verbs3-bench-");
}

// ---- What counts ----

TEST(OnlyWhatEndsInTheWindowCounts) {
  const struct {
    double begin, end;
    bool counts;
  } cases[] = {{0, 1, false},  {0, 2.999, false}, {0, 3, true},
               {2.9, 5, true}, {3, 12.999, true}, {12.9, 13, false},
               {4, 13, false}, {12.99, 60, false}};
  for (const bool put : {true, false}) {
    for (const auto& c : cases) {
      Bench bench(4);
      bench.Start(true);
      if (!put) {
        bench.BeginAndEnd(1);
        bench.Start(false);
      }
      bench.At(c.begin);
      EXPECT(bench.Begin() >= 0);
      bench.At(c.end);
      bench.End();
      const PhaseCounts counts = bench.source.Counts();
      EXPECT_EQ(counts.requests, c.counts ? 1u : 0u);
      EXPECT_EQ(counts.bytes, c.counts ? kSize : 0u);
      EXPECT_EQ(counts.latencies.count(), c.counts ? 1u : 0u);
    }
  }
}

TEST(NothingBeginsAfterTheDeadline) {
  Bench bench(4);
  bench.Start(true);
  bench.At(12.999);
  EXPECT(bench.Begin() >= 0);
  bench.At(13);
  EXPECT_EQ(bench.Begin(1), -1);
}

TEST(PhasesDoNotAddUp) {
  Bench bench(4);
  for (int phase = 0; phase < 3; ++phase) {
    bench.Start(true);
    bench.At(5);
    bench.BeginAndEnd(phase + 1);
    const PhaseCounts counts = bench.source.Counts();
    EXPECT_EQ(counts.requests, static_cast<uint64_t>(phase + 1));
    EXPECT_EQ(counts.latencies.count(), static_cast<uint64_t>(phase + 1));
    EXPECT_EQ(counts.objects, static_cast<size_t>(phase + 1));
  }
}

TEST(SlotsAddUp) {
  Bench bench(4);
  bench.Start(true);
  bench.At(5);
  for (const size_t slot : {0u, 1u, 2u, 3u}) {
    bench.Begin(slot);
  }
  for (const size_t slot : {2u, 0u, 3u, 1u}) {
    bench.End(slot, 0.001 * static_cast<double>(slot + 1));
  }
  const PhaseCounts counts = bench.source.Counts();
  EXPECT_EQ(counts.requests, 4u);
  EXPECT_EQ(counts.bytes, 4 * kSize);
  EXPECT(counts.latencies.Percentile(1).value() > 0.0039);
}

TEST(CancelledPhaseEndsAtOnce) {
  Bench bench(4);
  bench.Start(true);
  bench.At(5);
  bench.Begin();
  bench.source.Cancel();
  bench.End();
  EXPECT_EQ(bench.Begin(), -1);
  EXPECT(bench.source.start_time() <= fake_time);  // nobody waits for these
  EXPECT(bench.source.deadline() <= fake_time);
}

// ---- Percentiles ----

bool Near(double got, double want) {
  return std::abs(got - want) <= want * 0.005;
}

TEST(PercentilesUseTheNearestRank) {
  LatencyHistogram hundred;
  for (int i = 100; i > 0; --i) {
    hundred.Add(i / 1000.0);
  }
  EXPECT(Near(*hundred.Percentile(0.5), 0.050));  // the 50th of 100
  EXPECT(Near(*hundred.Percentile(0.501), 0.051));
  EXPECT(Near(*hundred.Percentile(0.99), 0.099));
  EXPECT(Near(*hundred.Percentile(1), 0.100));
  EXPECT(Near(*hundred.Percentile(0), 0.001));
  LatencyHistogram three;
  for (const double seconds : {0.3, 0.1, 0.2}) {
    three.Add(seconds);
  }
  EXPECT(Near(*three.Percentile(0.5), 0.2));
  EXPECT(Near(*three.Percentile(0.99), 0.3));
  LatencyHistogram one;
  one.Add(0.007);
  EXPECT(Near(*one.Percentile(0.5), 0.007));
  EXPECT(Near(*one.Percentile(0.99), 0.007));
  EXPECT(!LatencyHistogram().Percentile(0.5).has_value());
}

TEST(EveryLatencyIsKeptWithinHalfAPercent) {
  for (double seconds = 1e-6; seconds < 3000; seconds *= 1.07) {
    LatencyHistogram histogram;
    histogram.Add(seconds);
    EXPECT(Near(*histogram.Percentile(0.5), seconds));
  }
  LatencyHistogram extremes;
  for (const double seconds : {-1.0, 0.0, 1e9}) {
    extremes.Add(seconds);
  }
  EXPECT_EQ(extremes.count(), 3u);
  EXPECT(*extremes.Percentile(0) >= 0);
  EXPECT(*extremes.Percentile(1) > 3600);
}

TEST(HistogramsCanBeAdded) {
  LatencyHistogram a;
  LatencyHistogram b;
  a.Add(0.001);
  b.Add(0.1);
  b.Add(0.2);
  a.Add(b);
  EXPECT_EQ(a.count(), 3u);
  EXPECT(Near(*a.Percentile(0.5), 0.1));
}

// ---- The table ----

PhaseResult Measured(const std::string& name, uint64_t requests) {
  PhaseResult result;
  result.name = name;
  result.seconds = 10;
  result.counts.requests = requests;
  result.counts.bytes = requests * 100'000'000;
  result.counts.objects = 7;
  for (uint64_t i = 0; i < requests; ++i) {
    result.counts.latencies.Add(0.25);
  }
  result.retries = 3;
  result.cpu = CpuCores{1, 2, 0.5, 2.5};
  return result;
}

std::string Row(const std::string& table, const std::string& label) {
  const size_t start = table.find("\n" + label);
  if (start == std::string::npos) {
    return "no row " + label;
  }
  std::string row;
  for (const char c :
       table.substr(start + 1, table.find('\n', start + 1) - start - 1)) {
    if (c != ' ' || (!row.empty() && row.back() != ' ')) {
      row += c;
    }
  }
  return row;
}

TEST(TableShowsWhatWasMeasured) {
  const std::string table =
      ResultTable({Measured("RDMA PUT", 1000), Measured("RDMA GET", 500)});
  EXPECT_EQ(Row(table, "Throughput (GB/s)"), "Throughput (GB/s) 10.00 5.00");
  EXPECT_EQ(Row(table, "Throughput (Gb/s)"), "Throughput (Gb/s) 80.0 40.0");
  EXPECT_EQ(Row(table, "Requests per second"), "Requests per second 100 50");
  EXPECT_EQ(Row(table, "CPU cores, whole"),
            "CPU cores, whole machine 3.50 3.50");
  EXPECT_EQ(Row(table, "CPU cores per 10"), "CPU cores per 10 GB/s 3.50 7.00");
  EXPECT_EQ(Row(table, "Retries"), "Retries 3 3");
  EXPECT_EQ(Row(table, "Different objects"), "Different objects 7 7");
  EXPECT(Row(table, "Latency p50").find("250.") != std::string::npos ||
         Row(table, "Latency p50").find("249.") != std::string::npos);
}

TEST(WhatIsUnknownIsNotShownAsANumber) {
  PhaseResult empty = Measured("TCP PUT", 0);
  PhaseResult no_cpu = Measured("TCP GET", 10);
  no_cpu.cpu.reset();
  const std::string table = ResultTable({empty, no_cpu});
  EXPECT_EQ(Row(table, "Throughput (GB/s)"), "Throughput (GB/s) n/a 0.10");
  EXPECT_EQ(Row(table, "Requests per second"), "Requests per second n/a 1");
  EXPECT_EQ(Row(table, "Latency p99").substr(0, 24),
            "Latency p99 (ms) n/a 250");
  EXPECT_EQ(Row(table, "CPU cores per 10"), "CPU cores per 10 GB/s n/a n/a");
  EXPECT_EQ(Row(table, "CPU cores, verbs3"), "CPU cores, verbs3 only 2.50 n/a");
  for (const char* wrong : {"nan", "inf"}) {
    EXPECT(table.find(wrong) == std::string::npos);
  }
  EXPECT(table.find("No request of TCP PUT ended in the measured time") !=
         std::string::npos);
}

}  // namespace
}  // namespace verbs3
