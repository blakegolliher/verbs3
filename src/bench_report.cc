// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_report.h"

#include <algorithm>

#include "util.h"

namespace verbs3 {

namespace {

using Value = std::optional<double>;

Value BytesPerSecond(const PhaseResult& r) {
  return r.counts.requests
             ? Value(static_cast<double>(r.counts.bytes) / r.seconds)
             : std::nullopt;
}

Value RequestsPerSecond(const PhaseResult& r) {
  return r.counts.requests
             ? Value(static_cast<double>(r.counts.requests) / r.seconds)
             : std::nullopt;
}

Value Milliseconds(const Value& seconds) {
  return seconds ? Value(*seconds * 1000) : std::nullopt;
}

double Machine(const CpuCores& c) { return c.user + c.kernel + c.interrupts; }

// A row with one value of the CPU use
auto Cores(double (*get)(const CpuCores&)) {
  return [get](const PhaseResult& r) {
    return r.cpu ? Value(get(*r.cpu)) : std::nullopt;
  };
}

Value CoresPer10Gb(const PhaseResult& r) {
  const Value rate = BytesPerSecond(r);
  return r.cpu && rate ? Value(Machine(*r.cpu) / (*rate / 1e10)) : std::nullopt;
}

}  // namespace

std::string ResultTable(const std::vector<PhaseResult>& results) {
  std::string table = StrFormat("\n%-26s", "");
  for (const PhaseResult& r : results) {
    table += StrFormat("%12s", r.name.c_str());
  }
  table += "\n";
  const auto row = [&](const char* label, int digits, auto get) {
    table += StrFormat("%-26s", label);
    for (const PhaseResult& r : results) {
      const Value value = get(r);
      table += value ? StrFormat("%12.*f", digits, *value)
                     : StrFormat("%12s", "n/a");
    }
    table += "\n";
  };
  const auto scaled = [](Value value, double unit) {
    return value ? Value(*value / unit) : std::nullopt;
  };
  row("Throughput (GB/s)", 2,
      [&](const PhaseResult& r) { return scaled(BytesPerSecond(r), 1e9); });
  row("Throughput (Gb/s)", 1,
      [&](const PhaseResult& r) { return scaled(BytesPerSecond(r), 1e9 / 8); });
  row("Requests per second", 0, RequestsPerSecond);
  row("Latency p50 (ms)", 2, [](const PhaseResult& r) {
    return Milliseconds(r.counts.latencies.Percentile(0.5));
  });
  row("Latency p99 (ms)", 2, [](const PhaseResult& r) {
    return Milliseconds(r.counts.latencies.Percentile(0.99));
  });
  row("CPU cores, whole machine", 2, Cores(Machine));
  row("  user", 2, Cores([](const CpuCores& c) { return c.user; }));
  row("  kernel", 2, Cores([](const CpuCores& c) { return c.kernel; }));
  row("  interrupts", 2, Cores([](const CpuCores& c) { return c.interrupts; }));
  row("CPU cores per 10 GB/s", 2, CoresPer10Gb);
  row("CPU cores, verbs3 only", 2,
      Cores([](const CpuCores& c) { return c.process; }));
  row("Different objects", 0, [](const PhaseResult& r) {
    return Value(static_cast<double>(r.counts.objects));
  });
  row("Retries", 0, [](const PhaseResult& r) {
    return Value(static_cast<double>(r.retries));
  });

  if (std::any_of(results.begin(), results.end(),
                  [](const PhaseResult& r) { return r.retries > 0; })) {
    table +=
        "\nThe latency is that of the last attempt of a request. Earlier "
        "attempts and the pauses after them are not in it.\n";
  }
  for (const PhaseResult& r : results) {
    if (r.counts.requests == 0) {
      table += "\nNo request of " + r.name +
               " ended in the measured time. Use a longer --duration or a "
               "smaller --part-size.\n";
    }
  }
  return table;
}

}  // namespace verbs3
