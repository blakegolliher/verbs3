// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "counters.h"

#include <unistd.h>

#include <algorithm>
#include <charconv>

#include "util.h"

namespace verbs3 {

namespace {

struct CounterFile {
  const char* directory;
  const char* name;
  int bits;
  uint64_t unit;        // bytes, or 1
  const char* meaning;  // if it isn't 0
};
constexpr const char* kLoss = "  (packet loss or retries)";
constexpr const char* kCongestion = "  (congestion signals)";
constexpr CounterFile kFiles[] = {
    // these two count words of 4 bytes
    {"counters", "port_xmit_data", 64, 4, ""},
    {"counters", "port_rcv_data", 64, 4, ""},
    {"hw_counters", "rx_read_requests", 32, 1, ""},
    {"hw_counters", "rx_write_requests", 32, 1, ""},
    {"hw_counters", "out_of_sequence", 32, 1, kLoss},
    {"hw_counters", "packet_seq_err", 32, 1, kLoss},
    {"hw_counters", "local_ack_timeout_err", 32, 1, kLoss},
    {"hw_counters", "rnr_nak_retry_err", 32, 1, kLoss},
    {"hw_counters", "np_cnp_sent", 64, 1, kCongestion},
    {"hw_counters", "rp_cnp_handled", 64, 1, kCongestion},
};

std::string DirectoryOf(const Nic& nic, const std::string& sysfs) {
  return sysfs + "/class/infiniband/" + nic.ibdev + "/ports/" +
         std::to_string(nic.port) + "/";
}

// Without the unit
std::optional<uint64_t> ReadNumber(const std::string& file) {
  const std::string text = ReadLine(file);
  uint64_t number = 0;
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), number);
  if (error != std::errc() || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return number;
}

std::optional<uint64_t> ValueOf(const PortCounters* port,
                                const CounterFile& file) {
  if (!port) {
    return std::nullopt;
  }
  const auto found = port->values.find(file.name);
  return found == port->values.end() ? std::nullopt
                                     : std::optional(found->second);
}

std::optional<uint64_t> Increase(const std::optional<uint64_t>& before,
                                 const std::optional<uint64_t>& after,
                                 int bits) {
  if (!before || !after) {
    return std::nullopt;
  }
  if (*after >= *before) {
    return *after - *before;
  }
  // It either passed its last number, or it was reset. If it wasn't even half
  // way, it was reset.
  if (bits == 32 && *before >= uint64_t{1} << 31) {
    return *after + (uint64_t{1} << 32) - *before;
  }
  return std::nullopt;
}

}  // namespace

std::vector<PortCounters> ReadCounters(const std::vector<Nic>& nics,
                                       const std::string& sysfs) {
  std::vector<PortCounters> ports;
  std::vector<std::string> directories;
  uint64_t lifespan = 0;
  for (const Nic& n : nics) {
    const std::string directory = DirectoryOf(n, sysfs);
    if (std::find(directories.begin(), directories.end(), directory) !=
        directories.end()) {
      continue;
    }
    directories.push_back(directory);
    ports.push_back({n.ibdev + " port " + std::to_string(n.port), {}});
    lifespan = std::max(
        lifespan, ReadNumber(directory + "hw_counters/lifespan").value_or(0));
  }
  if (ports.empty()) {
    return ports;
  }
  // The driver answers from a cache for `lifespan` milliseconds after each
  // read, which is longer than a small transfer takes. Wait it out to get
  // current values.
  usleep(
      static_cast<useconds_t>(2000 * (std::min<uint64_t>(lifespan, 1000) + 5)));
  for (size_t i = 0; i < ports.size(); i++) {
    for (const CounterFile& f : kFiles) {
      if (const auto number =
              ReadNumber(directories[i] + f.directory + "/" + f.name)) {
        ports[i].values[f.name] = *number;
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
    const auto same =
        std::find_if(after.begin(), after.end(),
                     [&](const auto& p) { return p.port == earlier.port; });
    const PortCounters* const later = same == after.end() ? nullptr : &*same;
    PortChanges port{earlier.port, {}};
    for (const CounterFile& f : kFiles) {
      const std::optional<uint64_t> a = ValueOf(&earlier, f);
      const std::optional<uint64_t> b = ValueOf(later, f);
      if (!a && !b) {  // this NIC doesn't have it
        continue;
      }
      const std::optional<uint64_t> by = Increase(a, b, f.bits);
      port.by[f.name] = by ? std::optional(*by * f.unit) : std::nullopt;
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
    if (port.by.empty()) {
      text += "  none: this NIC doesn't have them\n";
    }
    for (const CounterFile& f : kFiles) {
      const auto found = port.by.find(f.name);
      if (found == port.by.end()) {
        continue;
      }
      text += StrFormat("  %-24s ", f.name);
      if (const std::optional<uint64_t> by = found->second) {
        text += "+" + (f.unit > 1 ? HumanBytes(*by) : std::to_string(*by)) +
                (*by ? f.meaning : "") + "\n";
      } else {
        text += "n/a, because it was reset or wasn't there all the time\n";
      }
    }
  }
  return text;
}

}  // namespace verbs3
