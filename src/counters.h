// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the ports of the NICs counted, from sysfs. A port counts everything that
// goes through it, so other traffic shows up here too.
#ifndef VERBS3_COUNTERS_H_
#define VERBS3_COUNTERS_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"

namespace verbs3 {

struct PortCounters {
  std::string port;                        // "mlx5_0 port 1"
  std::map<std::string, uint64_t> values;  // only those that there are
};
// Each port once, even if several addresses of it are used. Takes a few
// milliseconds. `sysfs` is for tests.
std::vector<PortCounters> ReadCounters(const std::vector<Nic>& nics,
                                       const std::string& sysfs = "/sys");

struct PortChanges {
  std::string port;
  // Empty: unknown, because the counter was reset, or it was there only once.
  // Counters of 32 bits start again at 0 after their last number. That is taken
  // into account once, so after more than 4 billion operations, this is too
  // low.
  std::map<std::string, std::optional<uint64_t>> by;
};
std::vector<PortChanges> ChangesBetween(const std::vector<PortCounters>& before,
                                        const std::vector<PortCounters>& after);

// Several lines for the user. `period` is what lies between the two times, such
// as "this run".
std::string CounterText(const std::vector<PortChanges>& changes,
                        const std::string& period);

}  // namespace verbs3

#endif  // VERBS3_COUNTERS_H_
