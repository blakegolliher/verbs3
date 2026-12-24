// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "session.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sched.h>

#include "route.h"
#include "util.h"

// Keeps this process, and with it the memory that it touches first, on the NUMA node of the NIC. That is only faster, so
// a failure doesn't matter.
static void bindToNode(int node)
{
    // Such as "0-63,128-191"
    const std::string list = readLine("/sys/devices/system/node/node" + std::to_string(node) + "/cpulist");
    cpu_set_t set;
    CPU_ZERO(&set);
    for(const char* p = list.c_str(); *p;) {
        char* e;
        const long a = strtol(p, &e, 10), b = *e == '-' ? strtol(e + 1, &e, 10) : a;
        for(long c = a; c <= b && c < CPU_SETSIZE; c++)
            CPU_SET(c, &set);
        p = *e == ',' ? e + 1 : e + strlen(e);
    }
    if(CPU_COUNT(&set))
        sched_setaffinity(0, sizeof(set), &set);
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

Session::Session(const Options& opt) : s3(loadS3Config(opt.endpoint, opt.profile, opt.region))
{
    s3.insecure = opt.insecure;
    s3.verbose = opt.verbose;
    const bool useRdma = opt.usesRdma();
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
        s += strFormat("NIC: %s port %d (%s, %s), %s, RDMA MTU %d, Ethernet MTU %d, GID index %d, NUMA node %d\n",
            n.ibdev.c_str(), n.port, n.netdev.c_str(), n.ipv4.c_str(), n.rate.c_str(), n.activeMtu, n.netMtu,
            n.gidIndex, n.numa);
    return rdma ? s + "RDMA: " + rdma->describe() + "\n" : s;
}

BufferPlan Session::plan(const Options& opt, uint64_t requestSize, uint64_t requests) const
{
    return planBuffers({requestSize, requests, opt.threads, opt.concurrency, rdma ? nics.size() : 0}, currentMemoryLimits());
}
