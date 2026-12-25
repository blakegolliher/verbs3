// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "bench_cleanup.h"
#include "bench_report.h"
#include "bench_source.h"
#include "cancel.h"
#include "cpu_usage.h"
#include "engine.h"
#include "options.h"
#include "plan.h"
#include "protocol.h"
#include "run_stats.h"
#include "s3_message.h"
#include "s3_url.h"
#include "scratch.h"
#include "session.h"
#include "thread.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {
namespace {

// All objects together have at least this size, so that they aren't one hot
// spot of the server.
constexpr uint64_t kMinTotalBytes = 16384 * kMib;

// There are at least this many objects for each request in flight, so that two
// requests for the same one at the same time are rare.
constexpr size_t kMinObjectsPerSlot = 2;

// Sleeps until `time()`. Calls it again and again, because the time can change
// when the phase is cancelled.
void SleepUntil(const std::function<double()>& time) {
  constexpr double kMaxStepSeconds = 0.05;
  double left = time() - Now();
  while (left > 0) {
    std::this_thread::sleep_for(
        std::chrono::duration<double>(std::min(left, kMaxStepSeconds)));
    left = time() - Now();
  }
}

// Measures the CPU use of a phase, on a thread of its own.
class CpuSampler {
 public:
  // `source` must outlive this. Throws Error.
  explicit CpuSampler(const BenchSource* source)
      : thread_(StartThread([this, source] {
          SleepUntil([source] { return source->start_time(); });
          before_ = SampleCpu();
          SleepUntil([source] { return source->deadline(); });
          after_ = SampleCpu();
        })) {}
  CpuSampler(const CpuSampler&) = delete;
  CpuSampler& operator=(const CpuSampler&) = delete;

  // Waits for the end of the phase. Call this only once.
  std::optional<CpuCores> Wait() {
    thread_.join();
    return CoresBetween(before_, after_);
  }

 private:
  std::optional<CpuSample> before_;
  std::optional<CpuSample> after_;
  // Last, because it uses the others.
  std::jthread thread_;
};

// Uploads or downloads for the time that the user chose. Throws Error or
// Interrupted.
PhaseResult RunPhase(const Options& options, const Session& session,
                     Engine& engine, BenchSource& source, Transport transport,
                     Transfer direction) {
  PhaseResult result;
  result.name = std::string(NameOf(transport)) +
                (direction == Transfer::kUpload ? " PUT" : " GET");
  result.seconds = options.duration;
  std::printf("%s for %.0f s...\n", result.name.c_str(), options.duration);
  std::fflush(stdout);

  engine.SetTransport(transport);
  source.StartPhase(direction, options.warmup, options.duration);
  CpuSampler cpu_sampler(&source);
  RunStats stats;
  try {
    stats = RunTransfer(options, session, engine, source, std::nullopt,
                        "this phase, with its warm-up and its end");
  } catch (...) {
    source.Cancel();  // Otherwise cpu_sampler goes on until the deadline.
    throw;
  }
  PrintRetries(stats.retries);
  result.counts = source.Counts();
  result.cores = cpu_sampler.Wait();
  result.retries = stats.retries.retries;
  return result;
}

// Runs all phases that the user asked for. Throws Error or Interrupted.
std::vector<PhaseResult> RunPhases(const Options& options,
                                   const Session& session, Engine& engine,
                                   BenchSource& source) {
  std::vector<PhaseResult> results;
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    if (!options.compare && transport != options.transport) {
      continue;
    }
    for (const Transfer direction : {Transfer::kUpload, Transfer::kDownload}) {
      results.push_back(
          RunPhase(options, session, engine, source, transport, direction));
    }
  }
  return results;
}

// Prints what is going to be measured, and what the setup took.
void PrintBenchSetup(const Options& options, const Session& session,
                     const Engine& engine, double seconds) {
  const BufferPlan& plan = engine.buffers();
  const size_t path_count = session.s3().paths.size();
  std::printf(
      "Endpoint: %zu path%s to the server, %d threads x %d requests, %s per "
      "request\n",
      path_count, path_count == 1 ? "" : "s", plan.threads, plan.concurrency,
      HumanBytes(options.part_size).c_str());
  std::fputs(session.About().c_str(), stdout);
  std::printf(
      "Setup took %.2f s: %zu request slots, each with a connection and a "
      "%sbuffer (%s%s)\n",
      seconds, plan.slots(), session.rdma() != nullptr ? "registered " : "",
      HumanBytes(plan.Bytes()).c_str(),
      engine.HasHugePages() ? ", huge pages" : "");
  PrintLimit(plan);
}

// Prints the results of all phases, and what to know about them.
void PrintResults(const Session& session,
                  const std::vector<PhaseResult>& results) {
  std::fputs(ResultTable(results).c_str(), stdout);
  if (session.s3().endpoints.front().tls) {
    std::printf(
        "\nThe endpoint is HTTPS: the TCP payload was encrypted on the wire, "
        "the RDMA payload was not.\n");
  }
}

// Runs all phases, deletes the objects, also after a failure, and prints the
// results. Throws Error, also if objects are left over, or Interrupted.
void MeasureAndCleanUp(const Options& options, const Session& session,
                       const S3Url& url, Engine& engine, BenchSource& source) {
  std::vector<PhaseResult> results;
  try {
    results = RunPhases(options, session, engine, source);
  } catch (...) {
    // The user has to know both, but this failure stays the one that counts.
    const std::string left_over = DeleteBenchObjects(engine, source, url);
    if (!left_over.empty()) {
      std::fprintf(stderr, "verbs3: %s\n", left_over.c_str());
    }
    throw;
  }
  const std::string left_over = DeleteBenchObjects(engine, source, url);
  PrintResults(session, results);
  if (!left_over.empty()) {
    throw Error(left_over);
  }
  // Deleting goes on after Ctrl-C. The exit code still has to say that somebody
  // interrupted the program.
  ThrowIfInterrupted();
}

}  // namespace

int RunBench(const Options& options) {
  const S3Url url = ParseS3Prefix(options.arguments[0]);
  const double start = Now();
  const Session session(options);
  BenchSource::Setup setup;
  FillRandom(&setup.seed, sizeof(setup.seed));
  RequireUnversionedBucket(*OpenControlConnection(session), url.bucket,
                           BenchSource::PrefixOf(url, setup.seed));
  EngineConfig config;
  config.buffers = session.Plan(options, options.part_size);
  config.verbose = options.verbose;
  Engine engine(&session.s3(), config, session.rdma());
  engine.OpenConnections(url.bucket);
  PrintBenchSetup(options, session, engine, Now() - start);

  setup.slot_count = engine.slots();
  setup.object_size = options.part_size;
  setup.capacity = std::max(engine.slots() * kMinObjectsPerSlot,
                            kMinTotalBytes / options.part_size);
  BenchSource source(url, setup);
  engine.FillBuffersWithRandomData();
  MeasureAndCleanUp(options, session, url, engine, source);
  return 0;
}

}  // namespace verbs3
