// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// One port of an RDMA NIC, with the IPv4 address that we use it by
struct Nic {
    std::string netdev; // ens2f0np0, or what is on top of it, such as a bond or a VLAN
    std::string ibdev;  // mlx5_0
    int port = 1;
    std::string ipv4;
    int gidIndex = -1;  // RoCE v2 GID of ipv4

    std::string rate;   // "200 Gb/sec (4X HDR)"
    int activeMtu = 0;  // RDMA MTU in bytes
    int netMtu = 0;     // Ethernet MTU
    int numa = -1;
    int trafficClass = -1; // that the system sets for all RDMA traffic, -1 if none
};

std::string localAddressFor(const std::string& serverIp); // the one the kernel would use. Throws Error.

// Every RoCE v2 IPv4 address of every RDMA NIC, so a port can be there more than once. This is only what identifies them,
// up to gidIndex above. `sysfs` is for tests.
std::vector<Nic> roceNics(const std::string& sysfs = "/sys");
void readDetails(Nic& nic, const std::string& sysfs = "/sys"); // the rest

// The 16 bytes of the RoCE GID of an IPv4 address
std::array<uint8_t, 16> gidOf(const std::string& ipv4);

// Port counters from sysfs. They are device-wide, so other traffic shows up in them too.
using Counters = std::map<std::string, uint64_t>;
Counters readCounters(const std::vector<Nic>& nics); // the sum
Counters operator-(const Counters& after, const Counters& before);
void printCounters(const Counters& delta, const char* period = "this run");
