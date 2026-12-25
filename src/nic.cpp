// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "nic.h"

#include <algorithm>
#include <arpa/inet.h>
#include <filesystem>
#include <infiniband/verbs.h>
#include <sys/socket.h>
#include <unistd.h>

#include "util.h"

namespace verbs3 {

namespace fs = std::filesystem;

// Ask the kernel which local address it would use, without sending anything.
std::string LocalAddressFor(const std::string& server_ip)
{
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(80);
    if(inet_pton(AF_INET, server_ip.c_str(), &to.sin_addr) != 1)
        throw Error("not an IPv4 address: " + server_ip);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in me{};
    socklen_t len = sizeof(me);
    const bool ok = fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
        getsockname(fd, reinterpret_cast<sockaddr*>(&me), &len) == 0;
    if(fd >= 0)
        close(fd);
    if(!ok)
        throw Error("no route to " + server_ip);
    char buf[INET_ADDRSTRLEN];
    return inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf));
}

static int ActiveMtu(const std::string& ibdev, int port)
{
    int mtu = 0, n = 0;
    ibv_device** devs = ibv_get_device_list(&n);
    for(int i = 0; i < n; i++) {
        if(ibdev != ibv_get_device_name(devs[i]))
            continue;
        if(ibv_context* c = ibv_open_device(devs[i])) {
            ibv_port_attr a{};
            if(ibv_query_port(c, port, &a) == 0)
                mtu = 128 << a.active_mtu; // IBV_MTU_256 is 1
            ibv_close_device(c);
        }
    }
    if(devs)
        ibv_free_device_list(devs);
    return mtu;
}

// "Global tclass=106", or empty. The driver then uses it for all RDMA traffic of this port.
static int SystemTrafficClass(const fs::path& device, int port)
{
    const std::string s = ReadLine(device / "tc" / std::to_string(port) / "traffic_class");
    const size_t eq = s.find("Global tclass=");
    return eq == s.npos ? -1 : atoi(s.c_str() + eq + 14);
}

// Sorted, because the order of a directory means nothing. Empty if there is no such directory.
static std::vector<fs::path> EntriesOf(const fs::path& directory)
{
    std::error_code ec;
    std::vector<fs::path> entries;
    for(const auto& entry : fs::directory_iterator(directory, ec))
        entries.push_back(entry.path());
    std::sort(entries.begin(), entries.end());
    return entries;
}

// The IPv4 address in a GID such as "0000:0000:0000:0000:0000:ffff:c000:0205", empty if it is something else
static std::string AddressInGid(const std::string& gid)
{
    unsigned b[4];
    if(sscanf(gid.c_str(), "0000:0000:0000:0000:0000:ffff:%2x%2x:%2x%2x", b, b + 1, b + 2, b + 3) != 4)
        return "";
    return StrFormat("%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

std::array<uint8_t, 16> GidOf(const std::string& ipv4)
{
    std::array<uint8_t, 16> gid{};
    gid[10] = 0xff;
    gid[11] = 0xff;
    if(inet_pton(AF_INET, ipv4.c_str(), &gid[12]) != 1)
        throw Error("not an IPv4 address: " + ipv4);
    return gid;
}

// The GID table knows more than the PCI device: it also has the addresses of bonds and VLANs on top of the port.
std::vector<Nic> RoceNics(const std::string& sysfs)
{
    static constexpr int kGidTableSize = 256;
    std::vector<Nic> nics;
    for(const fs::path& device : EntriesOf(fs::path(sysfs) / "class/infiniband"))
        for(const fs::path& port : EntriesOf(device / "ports"))
            for(int i = 0; i < kGidTableSize; i++) {
                const std::string index = std::to_string(i);
                Nic nic;
                nic.ipv4 = AddressInGid(ReadLine(port / "gids" / index));
                if(nic.ipv4.empty() || ReadLine(port / "gid_attrs/types" / index) != "RoCE v2")
                    continue;
                nic.ibdev = device.filename();
                nic.port = atoi(port.filename().c_str());
                nic.gid_index = i;
                nic.netdev = ReadLine(port / "gid_attrs/ndevs" / index);
                const bool known = std::any_of(nics.begin(), nics.end(), [&](const Nic& n) {
                    return n.ibdev == nic.ibdev && n.port == nic.port && n.ipv4 == nic.ipv4 && n.netdev == nic.netdev;
                });
                if(!known)
                    nics.push_back(nic);
            }
    return nics;
}

void ReadDetails(Nic& nic, const std::string& sysfs)
{
    const fs::path device = fs::path(sysfs) / "class/infiniband" / nic.ibdev;
    const std::string numa = ReadLine(device / "device/numa_node");
    nic.numa = numa.empty() ? -1 : atoi(numa.c_str());
    nic.rate = ReadLine(device / "ports" / std::to_string(nic.port) / "rate");
    nic.net_mtu = atoi(ReadLine(fs::path(sysfs) / "class/net" / nic.netdev / "mtu").c_str());
    nic.active_mtu = ActiveMtu(nic.ibdev, nic.port);
    nic.traffic_class = SystemTrafficClass(device, nic.port);
}

} // namespace verbs3
