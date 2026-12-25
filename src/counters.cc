// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "counters.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "nic.h"
#include "util.h"

namespace verbs3 {
namespace {

// One of the counters that a port can have.
struct CounterFile {
  // Below the directory of the port.
  const char* directory;
  const char* name;
  // How many the counter has. It starts again at 0 after its last number.
  int bits;
  // How many bytes the counter means with 1, or 1 if it counts something else.
  uint64_t unit;
  // What an increase means, or empty if it is normal.
  const char* meaning;
};

// The two counters for data count in words of 4 bytes.
constexpr uint64_t kWord = 4;

constexpr char kLoss[] = "  (packet loss or retries)";
constexpr char kCongestion[] = "  (congestion signals)";
constexpr CounterFile kFiles[] = {
    {"counters", "port_xmit_data", 64, kWord, ""},
    {"counters", "port_rcv_data", 64, kWord, ""},
    {"hw_counters", "rx_read_requests", 32, 1, ""},
    {"hw_counters", "rx_write_requests", 32, 1, ""},
    {"hw_counters", "out_of_sequence", 32, 1, kLoss},
    {"hw_counters", "packet_seq_err", 32, 1, kLoss},
    {"hw_counters", "local_ack_timeout_err", 32, 1, kLoss},
    {"hw_counters", "rnr_nak_retry_err", 32, 1, kLoss},
    {"hw_counters", "np_cnp_sent", 64, 1, kCongestion},
    {"hw_counters", "rp_cnp_handled", 64, 1, kCongestion},
};

// Returns the directory of the port, with a slash at the end.
std::string PortDirectoryOf(const std::string& sysfs, const Nic& nic) {
  return sysfs + "/class/infiniband/" + nic.ibdev + "/ports/" +
         std::to_string(nic.port) + "/";
}

// Returns the number in the file, or nothing if there is none.
std::optional<uint64_t> ReadNumber(const std::string& path) {
  return ParseByteCount(ReadLine(path));
}

// Waits until the driver reads the counters from the NIC again. After each time
// that it did so, it returns the same numbers for the "lifespan" that it states
// in milliseconds. That is longer than a small transfer takes.
void OutwaitCaches(const std::vector<std::string>& directories) {
  using std::chrono::milliseconds;
  constexpr uint64_t kMaxLifespanMs = 1000;
  constexpr uint64_t kMarginMs = 5;
  uint64_t lifespan_ms = 0;
  for (const std::string& directory : directories) {
    lifespan_ms =
        std::max(lifespan_ms,
                 ReadNumber(directory + "hw_counters/lifespan").value_or(0));
  }
  // Twice, because the cache can have been filled at the end of the last time.
  std::this_thread::sleep_for(
      milliseconds(2 * (std::min(lifespan_ms, kMaxLifespanMs) + kMarginMs)));
}

// Returns the value of a counter, or nothing if there is no such port or
// counter.
std::optional<uint64_t> ValueOf(const PortCounters* port,
                                const std::string& name) {
  if (port == nullptr) {
    return std::nullopt;
  }
  const auto found = port->values.find(name);
  if (found == port->values.end()) {
    return std::nullopt;
  }
  return found->second;
}

// Returns how much a counter with this many bits increased, or nothing if
// nobody can tell.
std::optional<uint64_t> Increase(const std::optional<uint64_t>& before,
                                 const std::optional<uint64_t>& after,
                                 int bits) {
  constexpr uint64_t kNumbersOf32Bits = uint64_t{1} << 32;
  if (!before || !after) {
    return std::nullopt;
  }
  if (*after >= *before) {
    return *after - *before;
  }
  // Either the counter started again at 0 after its last number, or somebody
  // reset it. The first is likely only if it was at least half way there.
  if (bits == 32 && *before >= kNumbersOf32Bits / 2) {
    return *after + kNumbersOf32Bits - *before;
  }
  return std::nullopt;
}

// Returns the port with this name, or null if there is none.
const PortCounters* FindPort(const std::vector<PortCounters>& ports,
                             const std::string& name) {
  const auto found = std::find_if(
      ports.begin(), ports.end(),
      [&name](const PortCounters& port) { return port.port == name; });
  return found == ports.end() ? nullptr : &*found;
}

// Returns what the user gets to see of an increase.
std::string IncreaseText(const std::optional<uint64_t>& increase,
                         const CounterFile& file) {
  if (!increase) {
    return "n/a, because it was reset or wasn't there all the time";
  }
  const std::string number =
      file.unit > 1 ? HumanBytes(*increase) : std::to_string(*increase);
  return "+" + number + (*increase > 0 ? file.meaning : "");
}

}  // namespace

std::vector<PortCounters> ReadCounters(const std::vector<Nic>& nics,
                                       const std::string& sysfs) {
  std::vector<PortCounters> ports;
  std::vector<std::string> directories;  // With the same indexes.
  for (const Nic& nic : nics) {
    const std::string directory = PortDirectoryOf(sysfs, nic);
    if (std::find(directories.begin(), directories.end(), directory) !=
        directories.end()) {
      continue;
    }
    directories.push_back(directory);
    ports.push_back({nic.ibdev + " port " + std::to_string(nic.port), {}});
  }
  if (ports.empty()) {
    return ports;
  }
  OutwaitCaches(directories);
  for (size_t i = 0; i < ports.size(); ++i) {
    for (const CounterFile& file : kFiles) {
      const std::optional<uint64_t> number =
          ReadNumber(directories[i] + file.directory + "/" + file.name);
      if (number) {
        ports[i].values[file.name] = *number;
      }
    }
  }
  return ports;
}

std::vector<PortChanges> ChangesBetween(
    const std::vector<PortCounters>& before,
    const std::vector<PortCounters>& after) {
  std::vector<PortChanges> changes;
  for (const PortCounters& earlier : before) {
    const PortCounters* const later = FindPort(after, earlier.port);
    PortChanges port{earlier.port, {}};
    for (const CounterFile& file : kFiles) {
      const std::optional<uint64_t> old_value = ValueOf(&earlier, file.name);
      const std::optional<uint64_t> new_value = ValueOf(later, file.name);
      if (!old_value && !new_value) {  // This NIC doesn't have it.
        continue;
      }
      std::optional<uint64_t> increase =
          Increase(old_value, new_value, file.bits);
      if (increase) {
        *increase *= file.unit;
      }
      port.increases[file.name] = increase;
    }
    changes.push_back(port);
  }
  return changes;
}

std::string CounterText(const std::vector<PortChanges>& changes,
                        const std::string& period) {
  std::string text;
  for (const PortChanges& port : changes) {
    text += "NIC counters of " + port.port + " for " + period +
            " (whole port, so other traffic counts too):\n";
    if (port.increases.empty()) {
      text += "  none: this NIC doesn't have them\n";
    }
    for (const CounterFile& file : kFiles) {
      const auto found = port.increases.find(file.name);
      if (found != port.increases.end()) {
        text += StrFormat("  %-24s %s\n", file.name,
                          IncreaseText(found->second, file).c_str());
      }
    }
  }
  return text;
}

}  // namespace verbs3
