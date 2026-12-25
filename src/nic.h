// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_NIC_H_
#define VERBS3_NIC_H_

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace verbs3 {

// One port of an RDMA NIC, with the IPv4 address that we use it by
struct Nic {
  // ens2f0np0, or what is on top of it, such as a bond or a VLAN
  std::string netdev;
  std::string ibdev;  // mlx5_0
  int port = 1;
  std::string ipv4;
  int gid_index = -1;  // RoCE v2 GID of ipv4

  std::string rate;    // "200 Gb/sec (4X HDR)"
  int active_mtu = 0;  // RDMA MTU in bytes
  int net_mtu = 0;     // Ethernet MTU
  int numa = -1;
  // that the system sets for all RDMA traffic, -1 if none
  int traffic_class = -1;
};

// the one the kernel would use. Throws Error.
std::string LocalAddressFor(const std::string& server_ip);

// Every RoCE v2 IPv4 address of every RDMA NIC, so a port can be there more
// than once. This is only what identifies them, up to gid_index above. `sysfs`
// is for tests.
std::vector<Nic> RoceNics(const std::string& sysfs = "/sys");
void ReadDetails(Nic& nic, const std::string& sysfs = "/sys");  // the rest

// The 16 bytes of the RoCE GID of an IPv4 address
std::array<uint8_t, 16> GidOf(const std::string& ipv4);

}  // namespace verbs3

#endif  // VERBS3_NIC_H_
