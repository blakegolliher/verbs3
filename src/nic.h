// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA NICs of this machine, as sysfs describes them.
#ifndef VERBS3_NIC_H_
#define VERBS3_NIC_H_

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace verbs3 {

// One port of an RDMA NIC, with the IPv4 address that connections use it by.
struct Nic {
  // ---- What identifies it, from RoceNics() ----

  // Such as "ens2f0np0", or what is on top of it, such as a bond or a VLAN.
  std::string netdev;
  // Such as "mlx5_0".
  std::string ibdev;
  int port = 1;
  std::string ipv4;
  // The place of the RoCE v2 GID of `ipv4` in the GID table.
  int gid_index = 0;

  // ---- What else sysfs says, from ReadDetails(). Nothing means unknown. ----

  // Such as "200 Gb/sec (4X HDR)".
  std::string rate;
  std::optional<int> ethernet_mtu;
  std::optional<int> numa_node;
  // What the system sets for all RDMA traffic of the port, or nothing if it
  // sets none.
  std::optional<int> traffic_class;
  // True if the system sets one that makes no sense. Then it isn't above.
  bool has_unclear_traffic_class = false;
};

// Returns the address that the kernel would use to reach this server. Sends
// nothing. Throws Error.
std::string LocalAddressFor(const std::string& server_ip);

// Returns every RoCE v2 IPv4 address of every RDMA NIC, so a port can be there
// more than once. Only tests have another `sysfs`.
std::vector<Nic> RoceNics(const std::string& sysfs = "/sys");

// Fills in the details of a NIC that RoceNics() returned.
void ReadDetails(Nic& nic, const std::string& sysfs = "/sys");

// Returns the RoCE GID of an IPv4 address. Throws Error if it isn't one.
std::array<uint8_t, 16> GidOf(const std::string& ipv4);

}  // namespace verbs3

#endif  // VERBS3_NIC_H_
