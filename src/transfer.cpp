// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "transfer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>

#include "util.h"

static constexpr uint64_t MAX_PARTS = 10000;

void throwErrno(const std::string& what)
{
    throw Error(what + ": " + strerror(errno));
}

int openDirect(const std::string& path, int flags, mode_t mode)
{
    int fd = open(path.c_str(), flags | O_DIRECT | O_CLOEXEC, mode);
    if(fd < 0 && errno == EINVAL) // e.g. tmpfs
        fd = open(path.c_str(), flags | O_CLOEXEC, mode);
    if(fd < 0)
        throwErrno("cannot open " + path);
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
    uint64_t part = roundUp(opt.partSize, DISK_BLOCK);
    if(largest > part * MAX_PARTS) {
        part = roundUp(largest / MAX_PARTS + 1, MIB);
        printf("Part size raised to %s, because S3 allows at most 10,000 parts per object.\n", humanBytes(part).c_str());
    }
    if(part > MAX_TOKEN_BYTES)
        throw Error("a file is too large: it would need parts above 4 GiB - 64 KiB");
    return part;
}

EngineConfig engineConfig(const Options& opt, const Totals& t, uint64_t partSize)
{
    EngineConfig c;
    c.verbose = opt.verbose;
    c.partSize = std::max<uint64_t>(DISK_BLOCK, std::min(partSize, t.largest));
    c.threads = int(std::min<uint64_t>(opt.threads, std::max<uint64_t>(1, t.parts)));
    c.concurrency = int(std::min<uint64_t>(autoConcurrency(opt, c.partSize), (t.parts + c.threads - 1) / c.threads));
    return c;
}

std::unique_ptr<S3Conn> controlConnection(const Session& s)
{
    auto c = std::make_unique<S3Conn>(s.s3, 0);
    c->cancelOn(&interrupted);
    return c;
}

RunStats runTransfer(const Options& opt, const Session& s, Engine& engine, Source& source, const Progress& progress)
{
    const Counters before = opt.verbose ? readCounters(s.nics) : Counters{};
    RunStats st = engine.run(source, &progress);
    if(opt.verbose && !s.nics.empty())
        printCounters(readCounters(s.nics) - before);
    return st;
}

void printSetup(const Options& opt, const Session& s, const Engine& e, uint64_t partSize, double seconds)
{
    if(opt.verbose)
        fputs(s.about().c_str(), stdout);
    printf("Setup took %.2f s: %zu %sbuffers of up to %s (%s%s), %zu connections\n", seconds, e.slots(),
        s.rdma ? "registered " : "", humanBytes(partSize).c_str(), humanBytes(e.bufferBytes()).c_str(),
        e.hugePages() ? ", huge pages" : "", e.slots());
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
