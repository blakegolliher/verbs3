// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "nic.h"

#include <arpa/inet.h>
#include <filesystem>
#include <ifaddrs.h>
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

static std::string netdevOf(const std::string& ipv4)
{
    ifaddrs* list = nullptr;
    getifaddrs(&list);
    std::string name;
    for(ifaddrs* i = list; i && name.empty(); i = i->ifa_next) {
        if(!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
            continue;
        char buf[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &((sockaddr_in*)i->ifa_addr)->sin_addr, buf, sizeof(buf));
        if(ipv4 == buf)
            name = i->ifa_name;
    }
    freeifaddrs(list);
    return name;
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
static int systemTrafficClass(const std::string& ibdev, int port)
{
    const std::string s =
        readLine("/sys/class/infiniband/" + ibdev + "/tc/" + std::to_string(port) + "/traffic_class");
    const size_t eq = s.find("Global tclass=");
    return eq == s.npos ? -1 : atoi(s.c_str() + eq + 14);
}

Nic nicWithAddress(const std::string& ipv4)
{
    Nic nic;
    nic.ipv4 = ipv4;
    nic.netdev = netdevOf(nic.ipv4);

    in_addr a{};
    inet_pton(AF_INET, nic.ipv4.c_str(), &a);
    const auto* b = reinterpret_cast<const unsigned char*>(&a);
    const std::string gid = strf("0000:0000:0000:0000:0000:ffff:%02x%02x:%02x%02x", b[0], b[1], b[2], b[3]);

    // Matching the GID table (rather than the netdev's PCI device) also covers bonds and VLANs.
    std::error_code ec;
    for(const auto& dev : fs::directory_iterator("/sys/class/infiniband", ec)) {
        for(const auto& port : fs::directory_iterator(dev.path() / "ports", ec)) {
            for(int i = 0; i < 256; i++) {
                const std::string g = readLine(port.path() / "gids" / std::to_string(i));
                if(g != gid || readLine(port.path() / "gid_attrs/types" / std::to_string(i)) != "RoCE v2")
                    continue;
                nic.ibdev = dev.path().filename();
                nic.port = atoi(port.path().filename().c_str());
                nic.gidIndex = i;
                nic.rate = readLine(port.path() / "rate");
                const std::string numa = readLine(dev.path() / "device/numa_node");
                nic.numa = numa.empty() ? -1 : atoi(numa.c_str());
                nic.netMtu = atoi(readLine("/sys/class/net/" + nic.netdev + "/mtu").c_str());
                nic.activeMtu = activeMtu(nic.ibdev, nic.port);
                nic.trafficClass = systemTrafficClass(nic.ibdev, nic.port);
                return nic;
            }
        }
    }
    throw Error((nic.netdev.empty() ? "no interface" : nic.netdev) + " with the address " + ipv4 +
        " is not an RDMA NIC with a RoCE v2 address");
}

Nic nicByName(const std::string& name)
{
    in_addr a;
    if(inet_pton(AF_INET, name.c_str(), &a) == 1)
        return nicWithAddress(name);
    const fs::path dir = "/sys/class/infiniband/" + name + "/ports";
    std::error_code ec;
    for(const auto& port : fs::directory_iterator(dir, ec))
        for(int i = 0; i < 256; i++) {
            unsigned b[4];
            const std::string g = readLine(port.path() / "gids" / std::to_string(i));
            if(readLine(port.path() / "gid_attrs/types" / std::to_string(i)) == "RoCE v2" &&
                sscanf(g.c_str(), "0000:0000:0000:0000:0000:ffff:%2x%2x:%2x%2x", b, b + 1, b + 2, b + 3) == 4)
                return nicWithAddress(strf("%u.%u.%u.%u", b[0], b[1], b[2], b[3]));
        }
    throw Error("no RDMA NIC '" + name + "' with a RoCE v2 IPv4 address. `ibdev2netdev` or `rdma link` list them.");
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

void printCounters(const Counters& delta)
{
    printf("NIC counters for this run (whole port, so other traffic counts too):\n");
    for(const auto& [k, v] : delta) {
        const bool loss = k == "out_of_sequence" || k == "packet_seq_err" || k == "local_ack_timeout_err" ||
            k == "rnr_nak_retry_err";
        printf("  %-24s +%s%s\n", k.c_str(), k.ends_with("_data") ? humanBytes(v).c_str() : std::to_string(v).c_str(),
            !v ? "" : loss ? "  (packet loss or retries)" : k.find("cnp") != k.npos ? "  (congestion signals)" : "");
    }
}
