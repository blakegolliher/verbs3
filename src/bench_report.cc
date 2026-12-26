// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_report.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "cpu_usage.h"
#include "protocol.h"
#include "s3_config.h"
#include "util.h"

namespace verbs3 {
namespace {

// The widths of the columns, in characters.
constexpr int kLabelWidth = 26;
constexpr int kValueWidth = 12;

// A number of the table, or nothing if it wasn't measured.
using Value = std::optional<double>;

// One row of the table.
struct Row {
  std::string label;
  int decimals = 0;
  // Returns the number for a phase.
  std::function<Value(const PhaseResult&)> value;
};

// Returns nothing if there is no number.
Value Divide(const Value& number, double divisor) {
  return number ? Value(*number / divisor) : std::nullopt;
}

// Returns the rate of what was counted, or nothing if no request ended in the
// measured time.
Value PerSecond(const PhaseResult& result, uint64_t count) {
  if (result.counts.requests == 0) {
    return std::nullopt;
  }
  return static_cast<double>(count) / result.seconds;
}

Value BytesPerSecond(const PhaseResult& result) {
  return PerSecond(result, result.counts.bytes);
}

// Returns the CPU use of everything that runs on this machine.
double WholeMachine(const CpuCores& cores) {
  return cores.user + cores.kernel + cores.interrupts;
}

Value CoresPer10GigabytesPerSecond(const PhaseResult& result) {
  const Value rate = Divide(BytesPerSecond(result), 10.0e9);
  if (!result.cores || !rate) {
    return std::nullopt;
  }
  return WholeMachine(*result.cores) / *rate;
}

// Returns a row with the latency that this share of the requests didn't exceed.
Row LatencyRow(const std::string& label, double share) {
  constexpr double kSecondsPerMillisecond = 1.0e-3;
  return {label, 2, [share](const PhaseResult& result) {
            return Divide(result.counts.latencies.Percentile(share),
                          kSecondsPerMillisecond);
          }};
}

// Returns a row with something about the CPU use.
Row CoresRow(const std::string& label, double (*select)(const CpuCores&)) {
  return {label, 2, [select](const PhaseResult& result) {
            return result.cores ? Value(select(*result.cores)) : std::nullopt;
          }};
}

// Returns all rows, in the order of the table.
std::vector<Row> Rows() {
  return {
      {"Throughput (GB/s)", 2,
       [](const PhaseResult& result) {
         return Divide(BytesPerSecond(result), 1.0e9);
       }},
      {"Throughput (Gb/s)", 1,
       [](const PhaseResult& result) {
         return Divide(BytesPerSecond(result), 1.0e9 / 8);
       }},
      {"Requests per second", 0,
       [](const PhaseResult& result) {
         return PerSecond(result, result.counts.requests);
       }},
      LatencyRow("Latency p50 (ms)", 0.5),
      LatencyRow("Latency p99 (ms)", 0.99),
      CoresRow("CPU cores, whole machine", WholeMachine),
      CoresRow("  user", [](const CpuCores& cores) { return cores.user; }),
      CoresRow("  kernel", [](const CpuCores& cores) { return cores.kernel; }),
      CoresRow("  interrupts",
               [](const CpuCores& cores) { return cores.interrupts; }),
      {"CPU cores per 10 GB/s", 2, CoresPer10GigabytesPerSecond},
      CoresRow("CPU cores, verbs3 only",
               [](const CpuCores& cores) { return cores.process; }),
      {"Different objects", 0,
       [](const PhaseResult& result) {
         return static_cast<double>(result.counts.objects);
       }},
      {"Retries", 0,
       [](const PhaseResult& result) {
         return static_cast<double>(result.retries);
       }},
  };
}

// Returns what the user has to know about the numbers.
std::string Notes(const std::vector<PhaseResult>& results) {
  std::string notes;
  if (std::any_of(
          results.begin(), results.end(),
          [](const PhaseResult& result) { return result.retries > 0; })) {
    notes +=
        "\nThe latency is that of the last attempt of a request. Earlier "
        "attempts and the pauses after them are not in it.\n";
  }
  for (const PhaseResult& result : results) {
    if (result.counts.requests == 0) {
      notes += "\nNo request of " + result.name +
               " ended in the measured time. Use a longer --duration or a "
               "smaller --part-size.\n";
    }
  }
  return notes;
}

// Returns true if a phase used this transport.
bool HasPhaseWith(const std::vector<PhaseResult>& results,
                  Transport transport) {
  return std::any_of(results.begin(), results.end(),
                     [transport](const PhaseResult& result) {
                       return result.transport == transport;
                     });
}

}  // namespace

std::string ResultTable(const std::vector<PhaseResult>& results) {
  std::string table = StrFormat("\n%-*s", kLabelWidth, "");
  for (const PhaseResult& result : results) {
    table += StrFormat("%*s", kValueWidth, result.name.c_str());
  }
  table += "\n";
  for (const Row& row : Rows()) {
    table += StrFormat("%-*s", kLabelWidth, row.label.c_str());
    for (const PhaseResult& result : results) {
      const Value value = row.value(result);
      table += value ? StrFormat("%*.*f", kValueWidth, row.decimals, *value)
                     : StrFormat("%*s", kValueWidth, "n/a");
    }
    table += "\n";
  }
  return table + Notes(results);
}

std::string EncryptionNote(const S3Config& s3, size_t slot_count,
                           const std::vector<PhaseResult>& results) {
  // S3Connection takes the paths in order, so the last ones can be unused.
  const size_t used = std::min(slot_count, s3.paths.size());
  size_t encrypted = 0;
  for (size_t i = 0; i < used; ++i) {
    if (s3.endpoints[s3.paths[i].endpoint].tls) {
      ++encrypted;
    }
  }
  if (encrypted == 0) {
    return "";
  }
  std::string note;
  if (HasPhaseWith(results, Transport::kTcp)) {
    note += encrypted == used
                ? "\nThe TCP payload was encrypted on the wire, because the "
                  "endpoint is HTTPS.\n"
                : "\nThe endpoints are mixed: TCP payload was encrypted on its "
                  "way to and from those with HTTPS, and not for those with "
                  "HTTP.\n";
  }
  if (HasPhaseWith(results, Transport::kRdma)) {
    note +=
        "\nThe RDMA payload was not encrypted. HTTPS only protects the "
        "requests.\n";
  }
  return note;
}

}  // namespace verbs3
