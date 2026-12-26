// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What a benchmark reads, writes, counts and says, with a clock that the tests
// set.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "bench_report.h"
#include "bench_source.h"
#include "cpu_usage.h"
#include "endpoint.h"
#include "latency_histogram.h"
#include "protocol.h"
#include "s3_config.h"
#include "s3_message.h"
#include "source.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr size_t kSize = 4096;
constexpr double kWarmup = 3;
constexpr double kDuration = 10;
constexpr size_t kSlots = 4;
constexpr Direction kUpload = Direction::kUpload;
constexpr Direction kDownload = Direction::kDownload;

// The clock of all benchmarks, in seconds.
double fake_time = 0;
double FakeNow() { return fake_time; }

// A benchmark without an engine: the test decides when requests begin and end.
// All benchmarks share one clock.
class Bench {
 public:
  explicit Bench(size_t capacity)
      : source_({.bucket = "bucket", .key = "x/"}, MakeSetup(capacity)) {
    fake_time = 100;
  }
  Bench(const Bench&) = delete;
  Bench& operator=(const Bench&) = delete;

  BenchSource& source() { return source_; }

  void Start(Direction direction) {
    source_.StartPhase(direction, kWarmup, kDuration);
  }
  // Sets the time in the phase: 0 is its start, 3 the start of the measurement.
  void SetTime(double seconds) const {
    fake_time = source_.start_time() - kWarmup + seconds;
  }

  // Begins a request. Returns the number of its object, or -1 if there is no
  // more.
  int Begin(size_t slot = 0) {
    tasks_[slot] = {};
    tasks_[slot].slot = slot;
    if (!source_.Next(tasks_[slot], buffers_[slot].data())) {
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
    source_.AttemptEnded(tasks_[slot], response);
  }
  // Ends the request with a success. A download gets what was uploaded.
  void End(size_t slot = 0, double latency = 0.001) {
    if (tasks_[slot].direction == kDownload) {
      BenchSource::PutMark(buffers_[slot].data(), kSize,
                           source_.MarkOf(tasks_[slot].item));
    }
    S3Response response;
    response.status = 200;
    response.seconds = latency;
    source_.AttemptEnded(tasks_[slot], response);
    Finish(slot, response);
  }
  // Makes the last request of the slot one that uses this transport.
  void SetTransport(Transport transport, size_t slot = 0) {
    if (transport == Transport::kRdma) {
      tasks_[slot].request.payload = RdmaTransfer{"token", kSize};
    } else {
      tasks_[slot].request.payload = HttpDownload{Buffer(slot), kSize};
    }
  }
  // Ends the request with whatever is in the buffer. Throws Error.
  void Finish(size_t slot, const S3Response& response) {
    source_.Finish(tasks_[slot], response, buffers_[slot].data());
  }
  // Begins and ends so many requests, one after the other. Returns their
  // objects.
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
  // Returns the kSize bytes that the last request of the slot has in memory.
  char* Buffer(size_t slot) { return buffers_[slot].data(); }

 private:
  static BenchSource::Setup MakeSetup(size_t capacity) {
    BenchSource::Setup setup;
    setup.capacity = capacity;
    setup.object_size = kSize;
    setup.seed = 1;
    setup.slot_count = kSlots;
    setup.clock = FakeNow;
    return setup;
  }

  BenchSource source_;
  std::array<std::array<char, kSize>, kSlots> buffers_{};
  std::array<Task, kSlots> tasks_;
};

// ---- Which objects ----

TEST(EveryPhaseStartsWithTheWholeWorkingSet) {
  Bench bench(8);
  bench.Start(kUpload);
  EXPECT(bench.BeginAndEnd(2) == (std::vector<int>{0, 1}));
  bench.Start(kDownload);  // Reads only what was written.
  EXPECT(bench.BeginAndEnd(4) == (std::vector<int>{0, 1, 0, 1}));
  bench.Start(kUpload);
  EXPECT(bench.BeginAndEnd(10) ==
         (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 0, 1}));
  bench.Start(kDownload);
  EXPECT(bench.BeginAndEnd(9) == (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 0}));
}

TEST(DownloadsReadWhatTheUploadsBeforeThemWrote) {
  Bench bench(8);
  bench.Start(kUpload);
  bench.BeginAndEnd(5);
  bench.Start(kUpload);
  bench.BeginAndEnd(3);
  bench.Start(kDownload);
  EXPECT(bench.BeginAndEnd(4) == (std::vector<int>{0, 1, 2, 0}));
  // But all that was ever written has to be deleted.
  EXPECT_EQ(bench.source().attempted(), 5U);
}

TEST(NothingToReadIsAnErrorAndNoDivisionByZero) {
  Bench bench(8);
  EXPECT_ERROR(bench.Start(kDownload), "nothing to read");
  bench.Start(kUpload);
  bench.SetTime(kWarmup + kDuration);
  EXPECT_EQ(bench.Begin(), -1);
  EXPECT_ERROR(bench.Start(kDownload), "nothing to read");
}

TEST(UnansweredUploadsAreNotReadButDeleted) {
  Bench bench(8);
  bench.Start(kUpload);
  bench.Begin(0);
  bench.End(0);
  bench.Begin(1);  // Never ends.
  bench.EndAttempt(1);
  EXPECT_EQ(bench.source().attempted(), 2U);
  EXPECT(bench.source().in_doubt() == std::vector<size_t>{1});
  EXPECT_ERROR(bench.Start(kDownload), "not all uploads ended");
}

// A later success says nothing about the attempts before it. Each of them
// can have created a version, and nobody knows its ID.
TEST(EveryUploadAttemptCounts) {
  Bench bench(8);
  bench.Start(kUpload);
  bench.Begin(0);
  bench.EndAttempt(0);
  bench.EndAttempt(0, 504);
  bench.EndAttempt(0, 503);  // Refused, so there is no version.
  bench.EndAttempt(0, 200, "v1");
  bench.Begin(1);
  bench.EndAttempt(1, 403);
  bench.Begin(2);
  bench.EndAttempt(2);
  bench.Begin(3);
  bench.End(3);  // Successful, but without an ID.
  EXPECT(bench.source().in_doubt() == (std::vector<size_t>{0, 0, 2}));
  EXPECT_EQ(bench.source().unknown_versions(), 4U);
  EXPECT_EQ(bench.source().versions().size(), 1U);
  EXPECT_EQ(bench.source().versions()[0].key, bench.source().KeyOf(0));
  EXPECT_EQ(bench.source().versions()[0].id, "v1");
}

TEST(DownloadsCreateNothing) {
  Bench bench(1);
  bench.Start(kUpload);
  bench.BeginAndEnd(1);
  bench.Start(kDownload);
  bench.Begin(0);
  bench.EndAttempt(0);
  bench.EndAttempt(0, 200, "v1");  // The version that it read.
  EXPECT(bench.source().in_doubt().empty());
  EXPECT(bench.source().versions().empty());
}

TEST(ReusedObjectsKeepTheirContents) {
  Bench bench(1);  // So both uploads are for the same object, at the same time.
  bench.Start(kUpload);
  EXPECT_EQ(bench.Begin(0), 0);
  EXPECT_EQ(bench.Begin(1), 0);
  EXPECT(std::equal(bench.Buffer(0), bench.Buffer(0) + kSize, bench.Buffer(1)));
  bench.End(0);
  bench.End(1);
  EXPECT_EQ(bench.source().attempted(), 1U);
}

TEST(WrongDataIsReportedForWhatItIs) {
  Bench bench(2);
  bench.Start(kUpload);
  bench.Begin();
  bench.Buffer(0)[0] ^= 1;
  S3Response response;
  response.status = 200;
  EXPECT_ERROR(bench.Finish(0, response), "changed during the upload");
  Bench other(2);
  other.Start(kUpload);
  other.BeginAndEnd(2);
  other.Start(kDownload);
  other.Begin();  // The buffer now holds something that nobody uploaded.
  EXPECT_ERROR(other.Finish(0, response), "GET s3://bucket/x/verbs3-bench-");
}

// With RDMA, the status describes the empty body. But a server that names a
// range moved something else than the object.
TEST(PartsAreNoObjects) {
  const struct {
    Transport transport;
    int status;
    const char* range;
    bool is_whole;
  } cases[] = {{Transport::kTcp, 200, "", true},
               {Transport::kTcp, 206, "", false},
               {Transport::kTcp, 206, "bytes 0-4095/4096", false},
               {Transport::kTcp, 200, "bytes 0-4095/8192", false},
               {Transport::kRdma, 200, "", true},
               {Transport::kRdma, 206, "bytes 0-4095/4096", true},
               {Transport::kRdma, 206, "bytes 0-4095/8192", false}};
  for (const auto& test_case : cases) {
    Bench bench(1);
    bench.Start(kUpload);
    bench.BeginAndEnd(1);
    bench.Start(kDownload);
    bench.Begin();
    bench.SetTransport(test_case.transport);
    bench.SetTime(5);
    S3Response response;
    response.status = test_case.status;
    if (*test_case.range != '\0') {
      response.headers["content-range"] = test_case.range;
    }
    BenchSource::PutMark(bench.Buffer(0), kSize, bench.source().MarkOf(0));
    if (test_case.is_whole) {
      bench.Finish(0, response);
    } else {
      EXPECT_ERROR(bench.Finish(0, response), "not for the whole object");
    }
    EXPECT_EQ(bench.source().Counts().requests, test_case.is_whole ? 1U : 0U);
  }
}

// The server may still store what it only accepted, after its deletion.
TEST(AcceptedUploadsAreInDoubt) {
  Bench bench(8);
  bench.Start(kUpload);
  bench.Begin(0);
  bench.EndAttempt(0, 202);
  EXPECT(bench.source().in_doubt() == std::vector<size_t>{0});
}

// ---- What counts ----

TEST(OnlyWhatEndsInTheWindowCounts) {
  const struct {
    double begin;
    double end;
    bool is_counted;
  } cases[] = {{0, 1, false},  {0, 2.999, false}, {0, 3, true},
               {2.9, 5, true}, {3, 12.999, true}, {12.9, 13, false},
               {4, 13, false}, {12.99, 60, false}};
  for (const Direction direction : {kUpload, kDownload}) {
    for (const auto& test_case : cases) {
      Bench bench(4);
      bench.Start(kUpload);
      if (direction == kDownload) {
        bench.BeginAndEnd(1);
        bench.Start(kDownload);
      }
      bench.SetTime(test_case.begin);
      EXPECT(bench.Begin() >= 0);
      bench.SetTime(test_case.end);
      bench.End();
      const PhaseCounts counts = bench.source().Counts();
      EXPECT_EQ(counts.requests, test_case.is_counted ? 1U : 0U);
      EXPECT_EQ(counts.bytes, test_case.is_counted ? kSize : 0U);
      EXPECT_EQ(counts.latencies.count(), test_case.is_counted ? 1U : 0U);
    }
  }
}

TEST(NothingBeginsAfterTheDeadline) {
  Bench bench(4);
  bench.Start(kUpload);
  bench.SetTime(12.999);
  EXPECT(bench.Begin() >= 0);
  bench.SetTime(13);
  EXPECT_EQ(bench.Begin(1), -1);
}

TEST(PhasesDoNotAddUp) {
  Bench bench(4);
  for (int phase = 0; phase < 3; ++phase) {
    bench.Start(kUpload);
    bench.SetTime(5);
    bench.BeginAndEnd(phase + 1);
    const PhaseCounts counts = bench.source().Counts();
    EXPECT_EQ(counts.requests, static_cast<uint64_t>(phase + 1));
    EXPECT_EQ(counts.latencies.count(), static_cast<uint64_t>(phase + 1));
    EXPECT_EQ(counts.objects, static_cast<size_t>(phase + 1));
  }
}

TEST(SlotsAddUp) {
  Bench bench(4);
  bench.Start(kUpload);
  bench.SetTime(5);
  for (const size_t slot : {0U, 1U, 2U, 3U}) {
    bench.Begin(slot);
  }
  for (const size_t slot : {2U, 0U, 3U, 1U}) {
    bench.End(slot, 0.001 * static_cast<double>(slot + 1));
  }
  const PhaseCounts counts = bench.source().Counts();
  EXPECT_EQ(counts.requests, 4U);
  EXPECT_EQ(counts.bytes, 4 * kSize);
  EXPECT(counts.latencies.Percentile(1).value() > 0.0039);
}

TEST(CancelledPhaseEndsAtOnce) {
  Bench bench(4);
  bench.Start(kUpload);
  bench.SetTime(5);
  bench.Begin();
  bench.source().Cancel();
  bench.End();
  EXPECT_EQ(bench.Begin(), -1);
  EXPECT(bench.source().start_time() <= fake_time);  // Nobody waits for these.
  EXPECT(bench.source().deadline() <= fake_time);
}

// ---- Percentiles ----

// Returns true if the difference is at most half a percent.
bool IsNear(double actual, double expected) {
  return std::abs(actual - expected) <= expected * 0.005;
}

TEST(PercentilesUseTheNearestRank) {
  LatencyHistogram hundred;
  for (int i = 100; i > 0; --i) {
    hundred.Add(i / 1000.0);
  }
  EXPECT(IsNear(*hundred.Percentile(0.5), 0.050));  // The 50th of 100.
  EXPECT(IsNear(*hundred.Percentile(0.501), 0.051));
  EXPECT(IsNear(*hundred.Percentile(0.99), 0.099));
  EXPECT(IsNear(*hundred.Percentile(1), 0.100));
  EXPECT(IsNear(*hundred.Percentile(0), 0.001));
  LatencyHistogram three;
  for (const double seconds : {0.3, 0.1, 0.2}) {
    three.Add(seconds);
  }
  EXPECT(IsNear(*three.Percentile(0.5), 0.2));
  EXPECT(IsNear(*three.Percentile(0.99), 0.3));
  LatencyHistogram one;
  one.Add(0.007);
  EXPECT(IsNear(*one.Percentile(0.5), 0.007));
  EXPECT(IsNear(*one.Percentile(0.99), 0.007));
  EXPECT(!LatencyHistogram().Percentile(0.5).has_value());
}

// This is the example of latency_histogram.h.
TEST(LatencyCountsAsTheMiddleOfItsBucket) {
  LatencyHistogram histogram;
  histogram.Add(0.001);
  EXPECT_EQ(std::lround(histogram.Percentile(1).value() * 1e9), 1'001'472);
}

TEST(EveryLatencyIsKeptWithinHalfAPercent) {
  double seconds = 1.0e-6;
  while (seconds < 3000) {
    LatencyHistogram histogram;
    histogram.Add(seconds);
    EXPECT(IsNear(*histogram.Percentile(0.5), seconds));
    seconds *= 1.07;
  }
  LatencyHistogram extremes;
  for (const double extreme : {-1.0, 0.0, 1.0e9}) {
    extremes.Add(extreme);
  }
  EXPECT_EQ(extremes.count(), 3U);
  EXPECT(*extremes.Percentile(0) >= 0);
  EXPECT(*extremes.Percentile(1) > 3600);
}

TEST(HistogramsCanBeAdded) {
  LatencyHistogram sum;
  LatencyHistogram other;
  sum.Add(0.001);
  other.Add(0.1);
  other.Add(0.2);
  sum.Merge(other);
  EXPECT_EQ(sum.count(), 3U);
  EXPECT(IsNear(*sum.Percentile(0.5), 0.1));
}

// ---- The table ----

// Returns a result with different numbers in all rows. Every fourth request
// took 0.4 seconds, and the others 0.1.
PhaseResult MakeResult(const std::string& name, uint64_t requests) {
  PhaseResult result;
  result.name = name;
  result.seconds = 10;
  result.counts.requests = requests;
  result.counts.bytes = requests * 100'000'000;
  result.counts.objects = 7;
  for (uint64_t i = 0; i < requests; ++i) {
    result.counts.latencies.Add(i % 4 == 0 ? 0.4 : 0.1);
  }
  result.retries = 3;
  result.cores =
      CpuCores{.user = 1, .kernel = 2, .interrupts = 0.5, .process = 2.5};
  return result;
}

// Returns the row with this label, with single spaces.
std::string Row(const std::string& table, const std::string& label) {
  const size_t newline = table.find("\n" + label);
  if (newline == std::string::npos) {
    return "no row " + label;
  }
  const size_t start = newline + 1;
  const std::string line = table.substr(start, table.find('\n', start) - start);
  std::string row;
  for (const char character : line) {
    const bool is_extra =
        character == ' ' && (row.empty() || row.back() == ' ');
    if (!is_extra) {
      row += character;
    }
  }
  return row;
}

// Returns the first value in the row with this label.
double FirstValue(const std::string& table, const std::string& label) {
  return std::stod(Row(table, label).substr(label.size()));
}

TEST(TableShowsWhatWasMeasured) {
  const std::string table =
      ResultTable({MakeResult("RDMA PUT", 1000), MakeResult("RDMA GET", 500)});
  EXPECT_EQ(Row(table, "Throughput (GB/s)"), "Throughput (GB/s) 10.00 5.00");
  EXPECT_EQ(Row(table, "Throughput (Gb/s)"), "Throughput (Gb/s) 80.0 40.0");
  EXPECT_EQ(Row(table, "Requests per second"), "Requests per second 100 50");
  EXPECT_EQ(Row(table, "CPU cores, whole"),
            "CPU cores, whole machine 3.50 3.50");
  EXPECT_EQ(Row(table, "  user"), "user 1.00 1.00");
  EXPECT_EQ(Row(table, "  kernel"), "kernel 2.00 2.00");
  EXPECT_EQ(Row(table, "  interrupts"), "interrupts 0.50 0.50");
  EXPECT_EQ(Row(table, "CPU cores per 10"), "CPU cores per 10 GB/s 3.50 7.00");
  EXPECT_EQ(Row(table, "Retries"), "Retries 3 3");
  EXPECT_EQ(Row(table, "Different objects"), "Different objects 7 7");
  EXPECT(IsNear(FirstValue(table, "Latency p50 (ms)"), 100));
  EXPECT(IsNear(FirstValue(table, "Latency p99 (ms)"), 400));
}

// Returns a configuration with a path to each of these endpoints.
S3Config ConfigWith(const std::vector<bool>& are_https) {
  S3Config s3;
  for (const bool is_https : are_https) {
    Path path;
    path.endpoint = s3.endpoints.size();
    s3.paths.push_back(path);
    Endpoint endpoint;
    endpoint.tls = is_https;
    s3.endpoints.push_back(endpoint);
  }
  return s3;
}

// Only what was really used counts, and not the first endpoint for all.
TEST(EncryptionIsClaimedOnlyWhereItWas) {
  constexpr size_t kEnough = 8;
  PhaseResult tcp;
  tcp.transport = Transport::kTcp;
  PhaseResult rdma;
  rdma.transport = Transport::kRdma;
  const std::string all = "TCP payload was encrypted on the wire";
  const std::string some = "The endpoints are mixed";
  const std::string none = "RDMA payload was not encrypted";
  const struct {
    std::vector<bool> are_https;
    size_t slot_count;
    std::vector<PhaseResult> results;
    // What the note says, and what it doesn't.
    std::vector<std::string> said;
    std::vector<std::string> unsaid;
  } cases[] = {
      {{true, true}, kEnough, {tcp, tcp}, {all}, {some, none}},
      {{true, false}, kEnough, {tcp}, {some}, {all, none}},
      {{false, true}, kEnough, {tcp}, {some}, {all, none}},
      {{true, false}, 1, {tcp}, {all}, {some, none}},
      {{true}, kEnough, {rdma}, {none}, {all, some}},
      {{true}, kEnough, {rdma, tcp}, {all, none}, {some}},
      {{false, true}, kEnough, {rdma, tcp}, {some, none}, {all}},
  };
  for (const auto& test_case : cases) {
    const std::string note =
        EncryptionNote(ConfigWith(test_case.are_https), test_case.slot_count,
                       test_case.results);
    for (const std::string& text : test_case.said) {
      EXPECT_CONTAINS(note, text);
    }
    for (const std::string& text : test_case.unsaid) {
      EXPECT(note.find(text) == std::string::npos);
    }
  }
  EXPECT_EQ(EncryptionNote(ConfigWith({false, false}), kEnough, {tcp, rdma}),
            "");
  EXPECT_EQ(EncryptionNote(ConfigWith({false, true}), 1, {tcp}), "");
}

TEST(WhatIsUnknownIsNotShownAsANumber) {
  const PhaseResult empty = MakeResult("TCP PUT", 0);
  PhaseResult no_cpu = MakeResult("TCP GET", 10);
  no_cpu.cores.reset();
  const std::string table = ResultTable({empty, no_cpu});
  EXPECT_EQ(Row(table, "Throughput (GB/s)"), "Throughput (GB/s) n/a 0.10");
  EXPECT_EQ(Row(table, "Requests per second"), "Requests per second n/a 1");
  EXPECT(Row(table, "Latency p99").starts_with("Latency p99 (ms) n/a "));
  EXPECT_EQ(Row(table, "CPU cores per 10"), "CPU cores per 10 GB/s n/a n/a");
  EXPECT_EQ(Row(table, "CPU cores, verbs3"), "CPU cores, verbs3 only 2.50 n/a");
  for (const char* wrong : {"nan", "inf"}) {
    EXPECT(table.find(wrong) == std::string::npos);
  }
  EXPECT_CONTAINS(table, "No request of TCP PUT ended in the measured time");
}

}  // namespace
}  // namespace verbs3
