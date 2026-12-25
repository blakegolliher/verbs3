// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the ports of the NICs counted, from sysfs. A port counts everything that
// goes through it, so other traffic shows up here, too.
#ifndef VERBS3_COUNTERS_H_
#define VERBS3_COUNTERS_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "nic.h"

namespace verbs3 {

// What the counters of a port said at some moment.
struct PortCounters {
  // Such as "mlx5_0 port 1".
  std::string name;
  // By the name of the counter. Has only those that this NIC has.
  std::map<std::string, uint64_t> values;
};

// Returns the counters of the ports of these NICs. There is one entry for each
// port, even if several addresses of it are used. Takes between 10 milliseconds
// and 2 seconds, depending on the driver. Only tests have another `sysfs`.
std::vector<PortCounters> ReadCounters(const std::vector<Nic>& nics,
                                       const std::string& sysfs = "/sys");

// How much the counters of a port increased.
struct PortChanges {
  // The same as PortCounters::name.
  std::string name;
  // By the name of the counter. Amounts of data are in bytes. Nothing means
  // unknown, because the counter was reset, or it was there only once. Counters
  // of 32 bits start again at 0 after their last number. That is taken into
  // account once, so after more than 4 billion operations, the increase is too
  // low.
  std::map<std::string, std::optional<uint64_t>> increases;
};

// Returns the increases from `before` to `after`, for the ports of `before`.
std::vector<PortChanges> ChangesBetween(const std::vector<PortCounters>& before,
                                        const std::vector<PortCounters>& after);

// Returns several lines for the user. `period` is what lies between the two
// times, such as "this run".
std::string CounterText(const std::vector<PortChanges>& changes,
                        const std::string& period);

}  // namespace verbs3

#endif  // VERBS3_COUNTERS_H_
