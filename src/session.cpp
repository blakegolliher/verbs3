// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "options.h"

#include <algorithm>
#include <utility>

#include "route.h"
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

void Session::chooseNics(const Options& opt)
{
    const std::vector<Nic> available = roceNics();
    if(opt.nics.empty()) {
        nics = followRoutes(s3.paths, available, localAddressFor);
    } else {
        nics = nicsNamed(opt.nics, available);
        s3.paths = pathsThrough(nics, s3.paths);
    }
    for(Nic& n : nics)
        readDetails(n);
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

BufferPlan Session::plan(const Options& opt, uint64_t requestSize, uint64_t requests) const
{
    return planBuffers({requestSize, requests, opt.threads, opt.concurrency, rdma ? nics.size() : 0}, memoryLimits());
}
