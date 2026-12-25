// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_
#define VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_

#include <string>
#include <vector>

#include "nic.h"
#include "support/temporary_directory.h"

namespace verbs3 {

// A directory with what sysfs says about the NICs of a machine.
class FakeSystem {
 public:
  FakeSystem() = default;
  FakeSystem(const FakeSystem&) = delete;
  FakeSystem& operator=(const FakeSystem&) = delete;

  // Fills one place of the GID table of a port, and describes the port as one
  // of a common NIC. `gid` is an IPv4 address or a complete GID.
  void AddGid(const std::string& device, int port, int index,
              const std::string& gid, const std::string& netdev,
              const std::string& type = "RoCE v2");

  // Sets a counter. `file` is "counters/..." or "hw_counters/...".
  void SetCounter(const std::string& device, int port, const std::string& file,
                  const std::string& value);
  void RemoveCounter(const std::string& device, int port,
                     const std::string& file);

  // Creates or replaces the file at this path with one line, or removes it.
  void Set(const std::string& path, const std::string& line);
  void Remove(const std::string& path);

  std::vector<Nic> Nics() const { return RoceNics(root()); }
  const std::string& root() const { return directory_.path(); }

 private:
  TemporaryDirectory directory_;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_
