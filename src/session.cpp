// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "options.h"

#include <algorithm>
#include <numeric>
#include <utility>

#include "util.h"

S3Url parseS3Url(const std::string& url)
{
    const std::string rest = url.starts_with("s3://") ? url.substr(5) : "";
    const size_t slash = rest.find('/');
    S3Url u{rest.substr(0, slash), slash == rest.npos ? "" : rest.substr(slash + 1)};
    if(u.bucket.empty())
        throw Error("not an S3 URL (s3://bucket/key): " + url);
    return u;
}

S3Url parseS3Prefix(const std::string& url)
{
    S3Url u = parseS3Url(url);
    if(!u.key.empty() && u.key.back() != '/')
        u.key += '/';
    return u;
}

int autoConcurrency(const Options& opt, uint64_t bufferSize)
{
    if(opt.concurrency)
        return opt.concurrency;
    // Measured: about 4 GiB in flight fills a 200 Gb/s link, and fewer than 64 requests don't.
    const uint64_t perThread = opt.threads * std::max<uint64_t>(bufferSize, 1);
    const uint64_t best = std::clamp<uint64_t>((4ull << 30) / perThread, 8, 32);
    const uint64_t memory = std::min(availableMemory() / 2, opt.rdma ? lockableMemory() : UINT64_MAX);
    return int(std::max<uint64_t>(1, std::min(best, memory / perThread)));
}

// Pick the NICs, and give every path to the server one of them. A path uses the same NIC for its HTTP
// requests and for RDMA. That matters for safety: within one NIC, the HTTP reply can't become visible in
// memory before the RDMA data that came before it. Between two NICs, nothing guarantees that order.
void Session::chooseNics(const Options& opt)
{
    if(opt.nics.empty()) { // follow the routing table
        for(Path& p : s3.paths) {
            const std::string local = localAddressFor(p.ip);
            const auto known = std::find_if(nics.begin(), nics.end(), [&](const Nic& n) { return n.ipv4 == local; });
            p.nic = size_t(known - nics.begin());
            if(known == nics.end())
                nics.push_back(nicWithAddress(local));
        }
        return;
    }
    for(size_t pos = 0; pos <= opt.nics.size();) {
        const size_t comma = std::min(opt.nics.find(',', pos), opt.nics.size());
        nics.push_back(nicByName(trim(opt.nics.substr(pos, comma - pos))));
        pos = comma + 1;
    }
    // Every address through every NIC, ordered so that any number of connections is spread evenly
    const std::vector<Path> addresses = std::exchange(s3.paths, {});
    const size_t a = addresses.size(), n = nics.size();
    for(size_t i = 0; i < a * n; i++) {
        Path p = addresses[i % a];
        p.nic = (i + i / std::lcm(a, n)) % n;
        p.source = nics[p.nic].ipv4;
        s3.paths.push_back(p);
    }
}

Session::Session(const Options& opt, bool useRdma) : s3(loadS3Config(opt.endpoint, opt.profile, opt.region))
{
    s3.insecure = opt.insecure;
    s3.verbose = opt.verbose;
    if(useRdma)
        requireRdmaLibraries(); // before anything else can fail because of it
    try {
        chooseNics(opt);
        // Before any thread starts or buffer is touched
        if(std::all_of(nics.begin(), nics.end(), [&](const Nic& n) { return n.numa == nics[0].numa; }))
            bindToNode(nics[0].numa);
    }
    catch(const Error&) {
        if(useRdma || !opt.nics.empty())
            throw;
        nics.clear();
    }
    if(useRdma)
        rdma = openRdma(nics, opt.rdmaSettings);
}

std::string Session::about() const
{
    std::string s;
    for(const Nic& n : nics)
        s += strf("NIC: %s port %d (%s, %s), %s, RDMA MTU %d, Ethernet MTU %d, GID index %d, NUMA node %d\n",
            n.ibdev.c_str(), n.port, n.netdev.c_str(), n.ipv4.c_str(), n.rate.c_str(), n.activeMtu, n.netMtu,
            n.gidIndex, n.numa);
    return rdma ? s + "RDMA: " + rdma->describe() + "\n" : s;
}
