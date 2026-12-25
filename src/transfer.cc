// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "transfer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cancel.h"
#include "counters.h"
#include "engine.h"
#include "options.h"
#include "plan.h"
#include "progress.h"
#include "protocol.h"
#include "run_stats.h"
#include "s3_connection.h"
#include "session.h"
#include "source.h"
#include "util.h"

namespace verbs3 {

Workload DivideIntoParts(const Options& options,
                         const std::vector<uint64_t>& file_sizes) {
  Workload workload;
  for (const uint64_t size : file_sizes) {
    workload.bytes += size;
    workload.largest_file = std::max(workload.largest_file, size);
  }
  workload.part_size = PartSizeFor(options.part_size, workload.largest_file);
  for (const uint64_t size : file_sizes) {
    workload.parts += PartCount(size, workload.part_size);
  }
  if (workload.part_size > RoundUp(options.part_size, kDiskBlock)) {
    std::printf(
        "Part size raised to %s, because S3 allows at most 10,000 parts per "
        "object.\n",
        HumanBytes(workload.part_size).c_str());
  }
  return workload;
}

EngineConfig EngineConfigFor(const Options& options, const Session& session,
                             const Workload& workload) {
  const uint64_t largest_part =
      std::min(workload.part_size, workload.largest_file);
  EngineConfig config;
  config.buffers = session.Plan(options, largest_part, workload.parts);
  config.verbose = options.verbose;
  return config;
}

std::unique_ptr<S3Connection> OpenControlConnection(const Session& session) {
  auto connection = std::make_unique<S3Connection>(&session.s3(), /*index=*/0);
  connection->CancelOn(&interrupted);
  return connection;
}

RunStats RunTransfer(const Options& options, const Session& session,
                     Engine& engine, Source& source,
                     const std::optional<Progress>& progress,
                     const std::string& period) {
  if (options.verbose == 0) {
    return engine.Run(source, progress);
  }
  const std::vector<PortCounters> before =
      ReadCounters(session.nics(), options.sysfs);
  const RunStats stats = engine.Run(source, progress);
  std::fputs(SlotTimeText(stats).c_str(), stdout);
  const std::vector<PortCounters> after =
      ReadCounters(session.nics(), options.sysfs);
  std::fputs(CounterText(ChangesBetween(before, after), period).c_str(),
             stdout);
  return stats;
}

void PrintSetup(const Options& options, const Session& session,
                const Engine& engine, double seconds) {
  const BufferPlan& plan = engine.buffers();
  if (options.verbose > 0) {
    std::fputs(session.About().c_str(), stdout);
  }
  std::printf(
      "Setup took %.2f s: %zu request slots, with %sbuffers for up to %s each "
      "(%s%s)\n",
      seconds, plan.slots(), session.rdma() != nullptr ? "registered " : "",
      HumanBytes(plan.request_size).c_str(), HumanBytes(plan.Bytes()).c_str(),
      engine.HasHugePages() ? ", huge pages" : "");
  PrintLimit(plan);
}

void PrintLimit(const BufferPlan& plan) {
  if (!plan.limit.empty()) {
    std::printf("Note: there are only %zu requests at a time, because %s.\n",
                plan.slots(), plan.limit.c_str());
  }
}

void PrintResult(const std::string& verb, const RunStats& stats,
                 Transport transport, size_t file_count) {
  if (stats.bytes == 0) {  // There was nothing that RDMA could move.
    const std::string files = file_count == 1
                                  ? "an empty file"
                                  : StrFormat("%zu empty files", file_count);
    std::printf("%s %s in %.2f s\n", verb.c_str(), files.c_str(),
                stats.seconds);
  } else {
    const double rate = static_cast<double>(stats.bytes) / stats.seconds;
    std::printf(
        "%s %s in %zu file%s in %.2f s: %.2f GB/s (%.1f Gb/s) over %s\n",
        verb.c_str(), HumanBytes(stats.bytes).c_str(), file_count,
        file_count == 1 ? "" : "s", stats.seconds, rate / 1.0e9,
        rate * 8 / 1.0e9, NameOf(transport));
  }
  PrintRetries(stats.retries);
}

}  // namespace verbs3
