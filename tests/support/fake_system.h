// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_
#define VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_

#include <stdlib.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "nic.h"
#include "util.h"

namespace verbs3 {

// A directory with what the system says about its NICs
class FakeSystem {
 public:
  FakeSystem() {
    char name[] = "/tmp/verbs3-test-XXXXXX";
    if (mkdtemp(name) == nullptr) {
      throw Error("cannot create a directory in /tmp");
    }
    root_ = name;
  }
  ~FakeSystem() { std::filesystem::remove_all(root_); }

  // `gid` is an IPv4 address or a complete GID.
  void AddGid(const std::string& device, int port, int index,
              const std::string& gid, const std::string& netdev,
              const std::string& type = "RoCE v2") {
    const std::filesystem::path at =
        root_ / "class/infiniband" / device / "ports" / std::to_string(port);
    Write(at / "gids" / std::to_string(index), AsGid(gid));
    Write(at / "gid_attrs/types" / std::to_string(index), type);
    Write(at / "gid_attrs/ndevs" / std::to_string(index), netdev);
    Write(at / "rate", "200 Gb/sec (4X HDR)");
    Write(root_ / "class/infiniband" / device / "device/numa_node", "1");
    Write(root_ / "class/net" / netdev / "mtu", "9000");
  }
  // `file` is "counters/..." or "hw_counters/...".
  void SetCounter(const std::string& device, int port, const std::string& file,
                  const std::string& value) {
    Write(root_ / "class/infiniband" / device / "ports" / std::to_string(port) /
              file,
          value);
  }
  void RemoveCounter(const std::string& device, int port,
                     const std::string& file) {
    std::filesystem::remove(root_ / "class/infiniband" / device / "ports" /
                            std::to_string(port) / file);
  }
  std::vector<Nic> Nics() const { return RoceNics(root_); }
  std::string root() const { return root_; }

 private:
  static std::string AsGid(const std::string& text) {
    unsigned b[4];
    if (sscanf(text.c_str(), "%u.%u.%u.%u", b, b + 1, b + 2, b + 3) != 4) {
      return text;
    }
    return StrFormat("0000:0000:0000:0000:0000:ffff:%02x%02x:%02x%02x", b[0],
                     b[1], b[2], b[3]);
  }
  static void Write(const std::filesystem::path& file,
                    const std::string& line) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file) << line << "\n";
  }

  std::filesystem::path root_;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_SYSTEM_H_
