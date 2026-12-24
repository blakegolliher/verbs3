// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "route.h"

#include <algorithm>
#include <iterator>
#include <numeric>

#include "util.h"

static bool samePort(const Nic& a, const Nic& b)
{
    return a.ibdev == b.ibdev && a.port == b.port;
}

// "There are: mlx5_0 (10.0.0.7), mlx5_1 (10.0.1.7)."
static std::string listOf(const std::vector<Nic>& nics)
{
    if(nics.empty())
        return "There is no RDMA NIC with a RoCE v2 IPv4 address.";
    std::string text;
    for(const Nic& n : nics)
        text += (text.empty() ? "There are: " : ", ") + n.ibdev + " (" + n.ipv4 + ")";
    return text + ".";
}

// The only NIC with this address, or none. An address is all that a connection can be bound to. So if two NICs have the
// same one, there is no way to choose between them.
static const Nic* findAddress(const std::string& ipv4, const std::vector<Nic>& available)
{
    const Nic* found = nullptr;
    for(const Nic& n : available) {
        if(n.ipv4 != ipv4)
            continue;
        if(found)
            throw Error("two RDMA NICs have the address " + ipv4 + ", so nothing can tell which one a connection uses: " +
                found->ibdev + strFormat(" port %d (", found->port) + found->netdev + ") and " +
                n.ibdev + strFormat(" port %d (", n.port) + n.netdev + ")");
        found = &n;
    }
    return found;
}

static const Nic& nicNamed(const std::string& name, const std::vector<Nic>& available)
{
    std::vector<Nic> matches;
    std::copy_if(available.begin(), available.end(), std::back_inserter(matches),
        [&](const Nic& n) { return n.ibdev == name; });
    if(matches.size() > 1)
        throw Error("RDMA NIC " + name + " has several addresses. Give the one to use with --nics. " + listOf(matches));
    const Nic* found = findAddress(matches.empty() ? name : matches[0].ipv4, available);
    if(!found)
        throw Error("--nics: '" + name + "' is not an RDMA NIC with a RoCE v2 address. " + listOf(available));
    return *found;
}

std::vector<Nic> nicsNamed(const std::string& list, const std::vector<Nic>& available)
{
    std::vector<Nic> nics;
    for(size_t pos = 0; pos <= list.size();) {
        const size_t comma = std::min(list.find(',', pos), list.size());
        const std::string name = trim(list.substr(pos, comma - pos));
        const Nic& nic = nicNamed(name, available);
        const bool again = std::any_of(nics.begin(), nics.end(),
            [&](const Nic& n) { return samePort(n, nic) && n.ipv4 == nic.ipv4; });
        if(again)
            throw Error("--nics: " + nic.ibdev + " (" + nic.ipv4 + ") is there twice");
        nics.push_back(nic);
        pos = comma + 1;
    }
    return nics;
}

std::vector<Path> pathsThrough(const std::vector<Nic>& nics, const std::vector<Path>& servers)
{
    // Taking the next server and the next NIC for every path is even, but comes back to the first pair after the least
    // common multiple of the two numbers. With 2 servers and 2 NICs, that is after 2 of the 4 pairs. So then the NICs
    // are rotated by one against the servers, which starts another cycle, of pairs that are all new.
    const size_t cycle = std::lcm(servers.size(), nics.size());
    std::vector<Path> paths;
    for(size_t i = 0; i < servers.size() * nics.size(); i++) {
        Path path = servers[i % servers.size()];
        path.nic = (i + i / cycle) % nics.size();
        path.source = nics[path.nic].ipv4;
        paths.push_back(path);
    }
    return paths;
}

std::vector<Nic> followRoutes(std::vector<Path>& servers, const std::vector<Nic>& available,
                              const std::function<std::string(const std::string&)>& localAddress)
{
    std::vector<Nic> nics;
    std::vector<Path> paths = servers;
    for(Path& path : paths) {
        path.source = localAddress(path.ip);
        const auto known = std::find_if(nics.begin(), nics.end(), [&](const Nic& n) { return n.ipv4 == path.source; });
        path.nic = size_t(known - nics.begin());
        if(known != nics.end())
            continue;
        const Nic* const nic = findAddress(path.source, available);
        if(!nic)
            throw Error("the route to " + path.ip + " starts at " + path.source + ", which is not an RDMA NIC with a "
                "RoCE v2 address. " + listOf(available) + " Choose one with --nics.");
        nics.push_back(*nic);
    }
    servers = std::move(paths);
    return nics;
}
