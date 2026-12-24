// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "transfer.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>

#include "util.h"

int openDirect(const std::string& path, int flags, mode_t mode)
{
    int fd = open(path.c_str(), flags | O_DIRECT | O_CLOEXEC, mode);
    if(fd < 0 && errno == EINVAL) // e.g. tmpfs
        fd = open(path.c_str(), flags | O_CLOEXEC, mode);
    if(fd < 0)
        throwSystemError(errno, "cannot open " + path);
    return fd;
}

void add(Totals& t, uint64_t fileSize, uint64_t partSize)
{
    t.bytes += fileSize;
    t.parts += partCount(fileSize, partSize);
    t.largest = std::max(t.largest, fileSize);
}

uint64_t choosePartSize(const Options& opt, uint64_t largest)
{
    const uint64_t part = partSizeFor(opt.partSize, largest);
    if(part > roundUp(opt.partSize, DISK_BLOCK))
        printf("Part size raised to %s, because S3 allows at most 10,000 parts per object.\n", humanBytes(part).c_str());
    return part;
}

EngineConfig engineConfig(const Options& opt, const Session& s, const Totals& t, uint64_t partSize)
{
    EngineConfig c;
    c.buffers = s.plan(opt, std::min(partSize, t.largest), t.parts);
    c.verbose = opt.verbose;
    return c;
}

std::unique_ptr<S3Conn> controlConnection(const Session& s)
{
    auto c = std::make_unique<S3Conn>(s.s3, 0);
    c->cancelOn(&interrupted);
    return c;
}

RunStats runTransfer(const Options& opt, const Session& s, Engine& engine, Source& source, const Progress* progress,
                     const char* period)
{
    if(!opt.verbose || s.nics.empty())
        return engine.run(source, progress);
    const Counters before = readCounters(s.nics);
    RunStats stats = engine.run(source, progress);
    printCounters(readCounters(s.nics) - before, period);
    return stats;
}

void printLimit(const BufferPlan& plan)
{
    if(!plan.limit.empty())
        printf("Note: there are only %zu requests at a time, because %s.\n", plan.slots(), plan.limit.c_str());
}

void printSetup(const Options& opt, const Session& s, const Engine& e, double seconds)
{
    const BufferPlan& plan = e.buffers();
    if(opt.verbose)
        fputs(s.about().c_str(), stdout);
    printf("Setup took %.2f s: %zu %sbuffers of up to %s (%s%s), %zu connections\n", seconds, plan.slots(),
        s.rdma ? "registered " : "", humanBytes(std::max<uint64_t>(plan.requestSize, 1)).c_str(),
        humanBytes(plan.bytes()).c_str(), e.hugePages() ? ", huge pages" : "", plan.slots());
    printLimit(plan);
}

void printResult(const char* verb, const RunStats& st, bool rdma, size_t files)
{
    const double rate = double(st.bytes) / st.seconds;
    printf("%s %s in %zu file%s in %.2f s: %.2f GB/s (%.1f Gb/s) over %s\n", verb, humanBytes(st.bytes).c_str(), files,
        files == 1 ? "" : "s", st.seconds, rate / 1e9, rate * 8 / 1e9, rdma ? "RDMA" : "TCP");
    printRetries(st.retries);
    const double both = st.waitingForDisk + st.waitingForNetwork;
    if(st.seconds > 0.5 && both > 0 && st.waitingForDisk / both > 0.6)
        printf("The local disk was the limit: on average %.0f%% of the active buffers were waiting for it, and only "
               "%.0f%% for the network.\n", 100 * st.waitingForDisk / both, 100 * st.waitingForNetwork / both);
}

int runCp(const Options& opt)
{
    if(opt.args.size() != 2)
        throw Error("usage: verbs3 cp <file> s3://bucket/key   or   verbs3 cp s3://bucket/key <file>");
    const bool from = opt.args[0].starts_with("s3://"), to = opt.args[1].starts_with("s3://");
    if(from == to)
        throw Error("exactly one side of cp must be an s3:// URL");
    return to ? uploadOne(opt, opt.args[0], parseS3Url(opt.args[1])) :
                downloadOne(opt, parseS3Url(opt.args[0]), opt.args[1]);
}
