// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "nic.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "file.h"
#include "util.h"

namespace verbs3 {
namespace {

// The kernel's number for a port, and the size of its GID table, have 8 bits.
constexpr int kLastPort = 255;
constexpr int kGidTableSize = 256;

// Returns the directory of an RDMA device, or that of all devices for an empty
// name.
std::string DirectoryOf(const std::string& sysfs, const std::string& ibdev) {
  return sysfs + "/class/infiniband/" + ibdev;
}

// Returns the IPv4 address in a GID such as
// "0000:0000:0000:0000:0000:ffff:c000:0205", or nothing if it is another kind.
std::optional<std::string> AddressInGid(const std::string& gid) {
  in6_addr address = {};
  if (inet_pton(AF_INET6, gid.c_str(), &address) != 1 ||
      !IN6_IS_ADDR_V4MAPPED(&address)) {
    return std::nullopt;
  }
  char ipv4[INET_ADDRSTRLEN];
  return inet_ntop(AF_INET, &address.s6_addr[12], ipv4, sizeof(ipv4));
}

// Returns what this entry of the GID table identifies, or nothing if it isn't a
// RoCE v2 address. The table knows more than the PCI device: it also has the
// addresses of bonds and VLANs on top of the port.
std::optional<Nic> NicAt(const std::string& sysfs, const std::string& ibdev,
                         int port, int gid_index) {
  const std::string directory =
      DirectoryOf(sysfs, ibdev) + "/ports/" + std::to_string(port);
  const std::string entry = std::to_string(gid_index);
  const std::optional<std::string> ipv4 =
      AddressInGid(ReadLine(directory + "/gids/" + entry));
  if (!ipv4 || ReadLine(directory + "/gid_attrs/types/" + entry) != "RoCE v2") {
    return std::nullopt;
  }
  Nic nic;
  nic.netdev = ReadLine(directory + "/gid_attrs/ndevs/" + entry);
  nic.ibdev = ibdev;
  nic.port = port;
  nic.ipv4 = *ipv4;
  nic.gid_index = gid_index;
  return nic;
}

bool Contains(const std::vector<Nic>& nics, const Nic& wanted) {
  return std::any_of(nics.begin(), nics.end(), [&wanted](const Nic& nic) {
    return IsSameNic(nic, wanted);
  });
}

// Adds the NICs of one port, except for those that are already there.
void AddNicsOfPort(const std::string& sysfs, const std::string& ibdev, int port,
                   std::vector<Nic>& nics) {
  for (int i = 0; i < kGidTableSize; ++i) {
    const std::optional<Nic> nic = NicAt(sysfs, ibdev, port, i);
    if (nic && !Contains(nics, *nic)) {
      nics.push_back(*nic);
    }
  }
}

// Fills in the traffic class of the NIC. The file says something like "Global
// tclass=106", or nothing if the system sets none. The driver uses it for all
// RDMA traffic of the port.
void ReadTrafficClass(const std::string& path, Nic& nic) {
  constexpr std::string_view kName = "Global tclass=";
  const std::string line = ReadLine(path);
  const size_t start = line.find(kName);
  if (start == std::string::npos) {
    nic.traffic_class = std::nullopt;
    nic.has_unclear_traffic_class = false;
    return;
  }
  nic.traffic_class =
      ParseInt(line.substr(start + kName.size()), 0, kMaxTrafficClass);
  nic.has_unclear_traffic_class = !nic.traffic_class.has_value();
}

}  // namespace

std::string LocalAddressFor(const std::string& server_ip) {
  constexpr uint16_t kAnyPort = 80;  // The route doesn't depend on it.
  sockaddr_in server = {};
  server.sin_family = AF_INET;
  server.sin_port = htons(kAnyPort);
  if (inet_pton(AF_INET, server_ip.c_str(), &server.sin_addr) != 1) {
    throw Error("not an IPv4 address: " + server_ip);
  }
  // Connecting a UDP socket sends nothing, but it chooses the route.
  const FileDescriptor udp(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  sockaddr_in local = {};
  socklen_t size = sizeof(local);
  if (!udp.is_open() ||
      connect(udp.get(), reinterpret_cast<const sockaddr*>(&server),
              sizeof(server)) != 0 ||
      getsockname(udp.get(), reinterpret_cast<sockaddr*>(&local), &size) != 0) {
    throw Error("no route to " + server_ip);
  }
  char address[INET_ADDRSTRLEN];
  return inet_ntop(AF_INET, &local.sin_addr, address, sizeof(address));
}

std::vector<Nic> RoceNics(const std::string& sysfs) {
  std::vector<Nic> nics;
  for (const std::string& ibdev : NamesIn(DirectoryOf(sysfs, ""))) {
    for (const std::string& name :
         NamesIn(DirectoryOf(sysfs, ibdev) + "/ports")) {
      if (const std::optional<int> port = ParseInt(name, 1, kLastPort)) {
        AddNicsOfPort(sysfs, ibdev, *port, nics);
      }
    }
  }
  return nics;
}

Nic WithDetails(const Nic& nic, const std::string& sysfs) {
  Nic detailed = nic;
  const std::string device = DirectoryOf(sysfs, nic.ibdev);
  const std::string port = std::to_string(nic.port);
  detailed.rate = ReadLine(device + "/ports/" + port + "/rate");
  detailed.ethernet_mtu = ParseInt(
      ReadLine(sysfs + "/class/net/" + nic.netdev + "/mtu"), 1, INT_MAX);
  // It says -1 if the machine has no such nodes, or doesn't tell.
  detailed.numa_node =
      ParseInt(ReadLine(device + "/device/numa_node"), 0, INT_MAX);
  ReadTrafficClass(device + "/tc/" + port + "/traffic_class", detailed);
  return detailed;
}

bool IsSameNic(const Nic& left, const Nic& right) {
  return left.ibdev == right.ibdev && left.port == right.port &&
         left.ipv4 == right.ipv4 && left.netdev == right.netdev;
}

std::array<uint8_t, 16> GidOf(const std::string& ipv4) {
  std::array<uint8_t, 16> gid = {};
  // An IPv6 address that stands for an IPv4 one: ::ffff:a.b.c.d.
  gid[10] = 0xff;
  gid[11] = 0xff;
  if (inet_pton(AF_INET, ipv4.c_str(), &gid[12]) != 1) {
    throw Error("not an IPv4 address: " + ipv4);
  }
  return gid;
}

}  // namespace verbs3
