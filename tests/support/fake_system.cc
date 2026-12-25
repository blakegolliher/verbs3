// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_system.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "nic.h"
#include "util.h"

namespace verbs3 {
namespace {

std::string DeviceDirectory(const std::string& device) {
  return "class/infiniband/" + device;
}

std::string PortDirectory(const std::string& device, int port) {
  return DeviceDirectory(device) + "/ports/" + std::to_string(port);
}

bool IsIpv4(const std::string& text) {
  in_addr address = {};
  return inet_pton(AF_INET, text.c_str(), &address) == 1;
}

// Returns the notation that sysfs has: eight groups of four digits.
std::string GidText(const std::string& ipv4) {
  const std::array<uint8_t, 16> gid = GidOf(ipv4);
  std::string text;
  for (size_t i = 0; i < gid.size(); i += 2) {
    text += StrFormat("%s%02x%02x", i == 0 ? "" : ":", gid[i], gid[i + 1]);
  }
  return text;
}

}  // namespace

void FakeSystem::AddGid(const std::string& device, int port, int index,
                        const std::string& gid, const std::string& netdev,
                        const std::string& type) {
  const std::string directory = PortDirectory(device, port);
  const std::string entry = std::to_string(index);
  Set(directory + "/gids/" + entry, IsIpv4(gid) ? GidText(gid) : gid);
  Set(directory + "/gid_attrs/types/" + entry, type);
  Set(directory + "/gid_attrs/ndevs/" + entry, netdev);
  Set(directory + "/rate", "200 Gb/sec (4X HDR)");
  Set(DeviceDirectory(device) + "/device/numa_node", "1");
  Set("class/net/" + netdev + "/mtu", "9000");
}

void FakeSystem::SetCounter(const std::string& device, int port,
                            const std::string& file, const std::string& value) {
  Set(PortDirectory(device, port) + "/" + file, value);
}

void FakeSystem::RemoveCounter(const std::string& device, int port,
                               const std::string& file) {
  Remove(PortDirectory(device, port) + "/" + file);
}

void FakeSystem::Set(const std::string& path, const std::string& line) {
  directory_.Write(path, line + "\n");
}

void FakeSystem::Remove(const std::string& path) { directory_.Remove(path); }

}  // namespace verbs3
