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

namespace fs = std::filesystem;

// Ask the kernel which local address it would use, without sending anything.
std::string localAddressFor(const std::string& serverIp)
{
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(80);
    if(inet_pton(AF_INET, serverIp.c_str(), &to.sin_addr) != 1)
        throw Error("not an IPv4 address: " + serverIp);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in me{};
    socklen_t len = sizeof(me);
    const bool ok = fd >= 0 && connect(fd, (sockaddr*)&to, sizeof(to)) == 0 &&
        getsockname(fd, (sockaddr*)&me, &len) == 0;
    if(fd >= 0)
        close(fd);
    if(!ok)
        throw Error("no route to " + serverIp);
    char buf[INET_ADDRSTRLEN];
    return inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf));
}

static int activeMtu(const std::string& ibdev, int port)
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
static int systemTrafficClass(const fs::path& device, int port)
{
    const std::string s = readLine(device / "tc" / std::to_string(port) / "traffic_class");
    const size_t eq = s.find("Global tclass=");
    return eq == s.npos ? -1 : atoi(s.c_str() + eq + 14);
}

// Sorted, because the order of a directory means nothing. Empty if there is no such directory.
static std::vector<fs::path> entriesOf(const fs::path& directory)
{
    std::error_code ec;
    std::vector<fs::path> entries;
    for(const auto& entry : fs::directory_iterator(directory, ec))
        entries.push_back(entry.path());
    std::sort(entries.begin(), entries.end());
    return entries;
}

// The IPv4 address in a GID such as "0000:0000:0000:0000:0000:ffff:c000:0205", empty if it is something else
static std::string addressInGid(const std::string& gid)
{
    unsigned b[4];
    if(sscanf(gid.c_str(), "0000:0000:0000:0000:0000:ffff:%2x%2x:%2x%2x", b, b + 1, b + 2, b + 3) != 4)
        return "";
    return strf("%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

std::array<uint8_t, 16> gidOf(const std::string& ipv4)
{
    std::array<uint8_t, 16> gid{};
    gid[10] = gid[11] = 0xff;
    if(inet_pton(AF_INET, ipv4.c_str(), &gid[12]) != 1)
        throw Error("not an IPv4 address: " + ipv4);
    return gid;
}

// The GID table knows more than the PCI device: it also has the addresses of bonds and VLANs on top of the port.
std::vector<Nic> roceNics(const std::string& sysfs)
{
    static constexpr int GID_TABLE_SIZE = 256;
    std::vector<Nic> nics;
    for(const fs::path& device : entriesOf(fs::path(sysfs) / "class/infiniband"))
        for(const fs::path& port : entriesOf(device / "ports"))
            for(int i = 0; i < GID_TABLE_SIZE; i++) {
                const std::string index = std::to_string(i);
                Nic nic;
                nic.ipv4 = addressInGid(readLine(port / "gids" / index));
                if(nic.ipv4.empty() || readLine(port / "gid_attrs/types" / index) != "RoCE v2")
                    continue;
                nic.ibdev = device.filename();
                nic.port = atoi(port.filename().c_str());
                nic.gidIndex = i;
                nic.netdev = readLine(port / "gid_attrs/ndevs" / index);
                const bool known = std::any_of(nics.begin(), nics.end(), [&](const Nic& n) {
                    return n.ibdev == nic.ibdev && n.port == nic.port && n.ipv4 == nic.ipv4 && n.netdev == nic.netdev;
                });
                if(!known)
                    nics.push_back(nic);
            }
    return nics;
}

void readDetails(Nic& nic, const std::string& sysfs)
{
    const fs::path device = fs::path(sysfs) / "class/infiniband" / nic.ibdev;
    const std::string numa = readLine(device / "device/numa_node");
    nic.numa = numa.empty() ? -1 : atoi(numa.c_str());
    nic.rate = readLine(device / "ports" / std::to_string(nic.port) / "rate");
    nic.netMtu = atoi(readLine(fs::path(sysfs) / "class/net" / nic.netdev / "mtu").c_str());
    nic.activeMtu = activeMtu(nic.ibdev, nic.port);
    nic.trafficClass = systemTrafficClass(device, nic.port);
}

static Counters readCounters(const Nic& nic)
{
    static const char* names[] = {"counters/port_xmit_data", "counters/port_rcv_data",
        "hw_counters/rx_read_requests", "hw_counters/rx_write_requests", "hw_counters/out_of_sequence",
        "hw_counters/packet_seq_err", "hw_counters/local_ack_timeout_err", "hw_counters/rnr_nak_retry_err",
        "hw_counters/np_cnp_sent", "hw_counters/rp_cnp_handled"};
    const std::string dir =
        "/sys/class/infiniband/" + nic.ibdev + "/ports/" + std::to_string(nic.port) + "/";
    // The driver answers from a cache for `lifespan` milliseconds after each read, which is longer
    // than a small transfer takes. Wait it out to get current values.
    usleep(2000 * (atoi(readLine(dir + "hw_counters/lifespan").c_str()) + 5));
    Counters c;
    for(const std::string n : names) {
        const std::string v = readLine(dir + n);
        if(v.empty() || !isdigit((unsigned char)v[0]))
            continue;
        const std::string key = n.substr(n.find('/') + 1);
        // the *_data counters count 4-byte words
        c[key] = std::stoull(v) * (key.ends_with("_data") ? 4 : 1);
    }
    return c;
}

Counters readCounters(const std::vector<Nic>& nics)
{
    Counters sum;
    for(const Nic& n : nics)
        for(const auto& [k, v] : readCounters(n))
            sum[k] += v;
    return sum;
}

Counters operator-(const Counters& after, const Counters& before)
{
    Counters d;
    for(const auto& [k, v] : after)
        if(auto it = before.find(k); it != before.end())
            d[k] = v >= it->second ? v - it->second : uint32_t(v - it->second); // some have only 32 bits
    return d;
}

void printCounters(const Counters& delta, const char* period)
{
    printf("NIC counters for %s (whole port, so other traffic counts too):\n", period);
    for(const auto& [k, v] : delta) {
        const bool loss = k == "out_of_sequence" || k == "packet_seq_err" || k == "local_ack_timeout_err" ||
            k == "rnr_nak_retry_err";
        printf("  %-24s +%s%s\n", k.c_str(), k.ends_with("_data") ? humanBytes(v).c_str() : std::to_string(v).c_str(),
            !v ? "" : loss ? "  (packet loss or retries)" : k.find("cnp") != k.npos ? "  (congestion signals)" : "");
    }
}
