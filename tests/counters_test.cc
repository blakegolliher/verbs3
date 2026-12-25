// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the ports counted, also if a counter is missing, starts again or was
// reset.
#include "counters.h"

#include <cstdint>
#include <optional>
#include <string>

#include "support/fake_system.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr char kReceived[] = "counters/port_rcv_data";
constexpr char kWrites[] = "hw_counters/rx_write_requests";
constexpr char kCongestion[] = "hw_counters/np_cnp_sent";
constexpr uint64_t kTwo32 = uint64_t{1} << 32;

// Lets a port count from `before` to `after`, and returns the result.
std::optional<uint64_t> Change(const std::string& file, uint64_t before,
                               uint64_t after) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.SetCounter("mlx5_0", 1, file, std::to_string(before));
  const auto first = ReadCounters(system.Nics(), system.root());
  system.SetCounter("mlx5_0", 1, file, std::to_string(after));
  const auto changes =
      ChangesBetween(first, ReadCounters(system.Nics(), system.root()));
  EXPECT_EQ(changes.size(), 1U);
  EXPECT_EQ(changes.front().increases.size(), 1U);
  return changes.front().increases.at(file.substr(file.find('/') + 1));
}

TEST(CountersAreSubtracted) {
  EXPECT_EQ(Change(kWrites, 100, 142).value(), 42U);
  EXPECT_EQ(Change(kWrites, 100, 100).value(), 0U);
  EXPECT_EQ(Change(kReceived, 100, 142).value(), 4 * 42U);  // In 4-byte words.
  EXPECT_EQ(Change(kReceived, 7, 7 + kTwo32).value(), 4 * kTwo32);
}

TEST(CountersOf32BitsStartAgain) {
  EXPECT_EQ(Change(kWrites, kTwo32 - 10, 5).value(), 15U);
  EXPECT_EQ(Change(kWrites, kTwo32 - 1, 0).value(), 1U);
}

TEST(ResetIsNotANumber) {
  // It was far from its end, so it didn't get there.
  EXPECT(!Change(kWrites, 1000, 5).has_value());
  // These have 64 bits.
  EXPECT(!Change(kReceived, kTwo32 - 10, 5).has_value());
  EXPECT(!Change(kCongestion, kTwo32 - 10, 5).has_value());
}

TEST(MissingIsNotZero) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.SetCounter("mlx5_0", 1, kWrites, "10");
  system.SetCounter("mlx5_0", 1, kReceived, "not a number");
  const auto before = ReadCounters(system.Nics(), system.root());
  EXPECT_EQ(before.at(0).values.size(), 1U);
  system.RemoveCounter("mlx5_0", 1, kWrites);
  system.SetCounter("mlx5_0", 1, kReceived, "5");
  const auto after = ReadCounters(system.Nics(), system.root());
  const auto changes = ChangesBetween(before, after);
  EXPECT(!changes.at(0).increases.at("rx_write_requests").has_value());
  EXPECT(!changes.at(0).increases.at("port_rcv_data").has_value());
  EXPECT_EQ(changes.at(0).increases.count("rx_read_requests"), 0U);
}

TEST(PortsStayApart) {
  FakeSystem system;
  system.AddGid("mlx5_0", 1, 1, "10.0.0.7", "ens0");
  system.AddGid("mlx5_0", 1, 2, "10.0.9.7", "ens0.9");  // The same port.
  system.AddGid("mlx5_0", 2, 1, "10.0.1.7", "ens1");
  system.AddGid("mlx5_1", 1, 1, "10.0.2.7", "ens2");
  const auto set = [&](const std::string& device, int port, int value) {
    system.SetCounter(device, port, kWrites, std::to_string(value));
  };
  set("mlx5_0", 1, 10);
  set("mlx5_0", 2, 1000);
  set("mlx5_1", 1, 0);
  const auto before = ReadCounters(system.Nics(), system.root());
  EXPECT_EQ(before.size(), 3U);
  set("mlx5_0", 1, 11);
  set("mlx5_0", 2, 5);  // A reset of one port says nothing about the others.
  set("mlx5_1", 1, 33);
  const auto after = ReadCounters(system.Nics(), system.root());
  const auto changes = ChangesBetween(before, after);
  EXPECT_EQ(changes.size(), 3U);
  EXPECT_EQ(changes.at(0).port, "mlx5_0 port 1");
  EXPECT_EQ(changes.at(0).increases.at("rx_write_requests").value(), 1U);
  EXPECT_EQ(changes.at(1).port, "mlx5_0 port 2");
  EXPECT(!changes.at(1).increases.at("rx_write_requests").has_value());
  EXPECT_EQ(changes.at(2).port, "mlx5_1 port 1");
  EXPECT_EQ(changes.at(2).increases.at("rx_write_requests").value(), 33U);
  // One port isn't there any more.
  const auto fewer = ChangesBetween(before, {after.at(0), after.at(2)});
  EXPECT_EQ(fewer.size(), 3U);
  EXPECT(!fewer.at(1).increases.at("rx_write_requests").has_value());
}

TEST(TextSaysWhatItKnows) {
  PortChanges first;
  first.port = "mlx5_0 port 1";
  first.increases = {{"port_rcv_data", 3 << 20}, {"rx_write_requests", 3},
                     {"out_of_sequence", 2},     {"np_cnp_sent", 1},
                     {"rp_cnp_handled", 0},      {"rx_read_requests", {}}};
  PortChanges second;
  second.port = "mlx5_1 port 1";
  const std::string text = CounterText({first, second}, "this run");
  for (const char* line :
       {"NIC counters of mlx5_0 port 1 for this run", "+3.0 MiB", "+3\n",
        "+2  (packet loss or retries)", "+1  (congestion signals)", "+0\n",
        "rx_read_requests         n/a", "NIC counters of mlx5_1 port 1",
        "  none"}) {
    if (text.find(line) == std::string::npos) {
      EXPECT_EQ(text, line);
    }
  }
  EXPECT(!text.empty());
}

}  // namespace
}  // namespace verbs3
