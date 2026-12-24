// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 bench: memory to memory, no disk
#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <optional>
#include <sys/resource.h>
#include <unistd.h>

#include "bench_report.h"
#include "bench_source.h"
#include "commands.h"
#include "engine.h"
#include "s3_url.h"
#include "scratch.h"
#include "session.h"
#include "thread.h"
#include "transfer.h"
#include "util.h"

namespace {

// Each phase runs this long before measuring starts. Counting from a standing start would miss the requests that are in
// flight at the end, which is a lot of data with large parts. And after some idle minutes, a server can need more than a
// second until it takes uploads at full speed.
constexpr double WARMUP = 3;

// Deleting the objects takes a few seconds, unless the server is in trouble.
constexpr double CLEANUP_SECONDS = 300;

// The CPU time since the start of the machine, or of the process, in seconds
struct CpuTime {
    double at = 0; // when this was
    CpuCores used; // seconds, not cores
};

// Nothing if the system doesn't tell
std::optional<CpuTime> readCpuTime() noexcept
{
    try {
        std::ifstream f("/proc/stat");
        std::string name;
        double v[8] = {}; // user nice system idle iowait irq softirq steal
        f >> name;
        for(double& x : v)
            f >> x;
        rusage u{};
        if(!f || name != "cpu" || getrusage(RUSAGE_SELF, &u) != 0)
            return std::nullopt;
        const double hz = double(sysconf(_SC_CLK_TCK));
        const auto sec = [](const timeval& t) { return double(t.tv_sec) + double(t.tv_usec) / 1e6; };
        return CpuTime{now(),
            {(v[0] + v[1]) / hz, v[2] / hz, (v[5] + v[6]) / hz, sec(u.ru_utime) + sec(u.ru_stime)}};
    }
    catch(const std::exception&) {
        return std::nullopt;
    }
}

std::optional<CpuCores> coresBetween(const std::optional<CpuTime>& a, const std::optional<CpuTime>& b)
{
    if(!a || !b || b->at <= a->at)
        return std::nullopt;
    const double seconds = b->at - a->at;
    return CpuCores{(b->used.user - a->used.user) / seconds, (b->used.kernel - a->used.kernel) / seconds,
        (b->used.interrupts - a->used.interrupts) / seconds, (b->used.process - a->used.process) / seconds};
}

// `time` is called again and again, because it can change when the phase is cancelled.
template<typename Time> void sleepUntil(Time time)
{
    for(double left; (left = time() - now()) > 0;)
        usleep(useconds_t(std::clamp(left * 1e6, 1.0, 50000.0)));
}

// Deletes all objects, or exactly the known versions if there are any
class DeleteSource : public Source {
public:
    DeleteSource(const BenchSource& bench, const std::string& bucket) :
        bench_(bench), bucket_(bucket), count_(bench.versions().empty() ? bench.attempted() : bench.versions().size()) {}

    bool usesBuffers() const override { return false; }

    bool next(Task& t, char*) override
    {
        const size_t n = next_++;
        if(n >= count_)
            return false;
        t.req.method = "DELETE";
        t.req.bucket = bucket_;
        if(bench_.versions().empty()) {
            t.req.key = bench_.keyOf(n);
        } else {
            t.req.key = bench_.versions()[n].key;
            t.req.query = {{"versionId", bench_.versions()[n].id}};
        }
        return true;
    }

    bool tolerate(const Task&, const S3Response&, const std::string& problem) override // the others still have to go
    {
        const std::lock_guard lock(mutex_);
        if(failures_++ == 0)
            firstProblem_ = problem;
        return true;
    }

    size_t count() const { return count_; }
    // Not before the run is over
    size_t failures() const { return failures_; }
    const std::string& first_problem() const { return firstProblem_; }

private:
    const BenchSource& bench_;
    const std::string bucket_;
    const size_t count_;
    std::atomic<size_t> next_{0};
    std::mutex mutex_;
    size_t failures_ = 0; // guarded by mutex_, like the next one
    std::string firstProblem_;
};

// Deletes every object that the benchmark may have written, even after Ctrl-C. Returns what went wrong.
std::string deleteObjects(Engine& engine, const BenchSource& bench, const S3Url& url)
{
    DeleteSource source(bench, url.bucket);
    const std::string names = " objects whose names start with s3://" + url.bucket + "/" + bench.prefix() + ": ";
    try {
        engine.cleanUp(source, CLEANUP_SECONDS);
    }
    catch(const std::exception& e) {
        return strFormat("could not delete all of the %zu", source.count()) + names + e.what();
    }
    if(source.failures())
        return strFormat("could not delete %zu of %zu", source.failures(), source.count()) + names + source.first_problem();
    if(bench.attempted() > source.count()) // uploads whose answer never came, and with it the version
        return strFormat("there may be old versions of up to %zu", bench.attempted() - source.count()) + names +
            "their uploads were interrupted";
    return "";
}

PhaseResult runPhase(const Options& opt, const Session& s, Engine& engine, BenchSource& source, Transport transport,
    bool put)
{
    PhaseResult result;
    result.name = std::string(nameOf(transport)) + (put ? " PUT" : " GET");
    result.seconds = opt.duration;
    printf("%s for %.0f s...\n", result.name.c_str(), opt.duration);
    fflush(stdout);

    engine.setTransport(transport);
    source.startPhase(put, WARMUP, opt.duration);
    std::optional<CpuTime> atStart, atDeadline;
    std::jthread sampler = startThread([&] {
        sleepUntil([&] { return source.start_time(); });
        atStart = readCpuTime();
        sleepUntil([&] { return source.deadline(); });
        atDeadline = readCpuTime();
    });
    RunStats stats;
    try {
        stats = runTransfer(opt, s, engine, source, nullptr, "this phase, with its warm-up and its end");
    }
    catch(...) {
        source.cancel(); // otherwise the sampler goes on until the deadline
        throw;
    }
    sampler.join();
    printRetries(stats.retries);
    result.counts = source.counts();
    result.cpu = coresBetween(atStart, atDeadline);
    result.retries = stats.retries.retries;
    return result;
}

std::vector<PhaseResult> runPhases(const Options& opt, const Session& s, Engine& engine, BenchSource& source)
{
    std::vector<PhaseResult> results;
    for(const Transport transport : {Transport::kRdma, Transport::kTcp}) {
        if(!opt.compare && transport != opt.transport)
            continue;
        for(const bool put : {true, false})
            results.push_back(runPhase(opt, s, engine, source, transport, put));
    }
    return results;
}

} // namespace

int runBench(const Options& opt)
{
    const S3Url url = parseS3Prefix(opt.args[0]);
    const double t0 = now();
    const Session s(opt);
    requireUnversionedBucket(*controlConnection(s), url.bucket);
    EngineConfig cfg;
    cfg.buffers = s.plan(opt, opt.partSize);
    cfg.verbose = opt.verbose;
    Engine engine(s.s3, cfg, s.rdma.get());
    engine.openConnections(url.bucket);
    printf("Endpoint: %zu path%s to the server, %d threads x %d requests, %s per request\n", s.s3.paths.size(),
        s.s3.paths.size() == 1 ? "" : "s", cfg.buffers.threads, cfg.buffers.concurrency,
        humanBytes(opt.partSize).c_str());
    fputs(s.about().c_str(), stdout);
    printf("Setup took %.2f s: %zu request slots, each with a connection and a %sbuffer (%s%s)\n", now() - t0,
        engine.slots(), s.rdma ? "registered " : "", humanBytes(cfg.buffers.bytes()).c_str(),
        engine.hasHugePages() ? ", huge pages" : "");
    printLimit(cfg.buffers);

    BenchSource::Setup setup;
    // Enough objects that no two requests share one, and at least 16 GiB so that it isn't one hot spot
    setup.capacity = std::max<size_t>(engine.slots() * 2, 16384 * MIB / opt.partSize);
    setup.objectSize = opt.partSize;
    setup.slots = engine.slots();
    fillRandom(&setup.seed, sizeof setup.seed);
    BenchSource source(url, setup);
    engine.fillBuffers();

    std::vector<PhaseResult> results;
    std::exception_ptr failure;
    try {
        results = runPhases(opt, s, engine, source);
    }
    catch(...) {
        failure = std::current_exception();
    }
    const std::string leftOver = deleteObjects(engine, source, url);
    if(failure) {
        if(!leftOver.empty())
            fprintf(stderr, "verbs3: %s\n", leftOver.c_str());
        std::rethrow_exception(failure);
    }

    fputs(resultTable(results).c_str(), stdout);
    if(s.s3.endpoints[0].tls)
        printf("\nThe endpoint is HTTPS: the TCP payload was encrypted on the wire, the RDMA payload was not.\n");
    if(!leftOver.empty())
        throw Error(leftOver);
    return interrupted ? 130 : 0; // while deleting, which went on
}
