// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// One port of an RDMA NIC, with the IPv4 address that we use it by
struct Nic {
    std::string netdev; // ens2f0np0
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
Nic nicWithAddress(const std::string& ipv4);              // throws Error if that isn't an RDMA NIC
Nic nicByName(const std::string& name);                   // "mlx5_1" or an IPv4 address of it

// Port counters from sysfs. They are device-wide, so other traffic shows up in them too.
using Counters = std::map<std::string, uint64_t>;
Counters readCounters(const std::vector<Nic>& nics); // the sum
Counters operator-(const Counters& after, const Counters& before);
void printCounters(const Counters& delta);
