// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 bench: memory to memory, no disk
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sys/resource.h>
#include <unistd.h>

#include "engine.h"
#include "ops.h"
#include "options.h"
#include "scratch.h"
#include "transfer.h"
#include "util.h"

namespace {

// CPU time of the whole machine and of this process, in seconds. Much of the cost of TCP is kernel
// work in interrupts that is not charged to any process, so the process alone would look too cheap.
struct Cpu {
    double user = 0, kernel = 0, irq = 0, process = 0;
};

Cpu readCpu()
{
    std::ifstream f("/proc/stat");
    std::string name;
    double v[8] = {}; // user nice system idle iowait irq softirq steal
    f >> name;
    for(double& x : v)
        f >> x;
    const double hz = double(sysconf(_SC_CLK_TCK));
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    const auto sec = [](const timeval& t) { return double(t.tv_sec) + double(t.tv_usec) / 1e6; };
    return {(v[0] + v[1]) / hz, v[2] / hz, (v[5] + v[6]) / hz, sec(u.ru_utime) + sec(u.ru_stime)};
}

// Each phase runs this long before measuring starts. Counting from a standing start would miss the
// requests that are in flight at the end, which is a lot of data with large parts. And after some idle
// minutes, a server can need more than a second until it takes uploads at full speed.
constexpr double WARMUP = 3;

// Deleting the objects takes a few seconds, unless the server is in trouble.
constexpr double CLEANUP_SECONDS = 300;

template<typename F> void sleepUntil(F t) // t() is read again and again, because it can be cancelled
{
    for(double left; (left = t() - now()) > 0;)
        usleep(useconds_t(std::clamp(left * 1e6, 1.0, 50000.0)));
}

class BenchSource : public Source {
public:
    BenchSource(const S3Url& url, size_t objects, size_t size, uint64_t seed) :
        url_(url), size_(size), seed_(seed), limit_(objects) {}

    void startPhase(bool put, double seconds)
    {
        if(!put)
            limit_ = std::min<size_t>(limit_, count_); // read only what was written
        put_ = put;
        count_ = bytes_ = 0;
        start_ = now() + WARMUP;
        deadline_ = start_ + seconds;
    }
    void cancel() { start_ = deadline_ = 0; }
    double start() const override { return start_; }
    double deadline() const { return deadline_; }

    std::string prefix() const { return url_.key + strf("verbs3-bench-%016llx/", (unsigned long long)seed_); }
    std::string key(size_t i) const { return prefix() + strf("%06zu", i); }
    size_t objects() const { return written_; } // in all phases; a later phase can write fewer than an earlier one
    uint64_t bytesInTime() const { return bytes_; }

    struct Version {
        std::string key, id;
    };
    const std::vector<Version>& versions() const { return versions_; } // not while a phase runs

    bool next(size_t, Task& t, char* buf) override
    {
        if(now() >= deadline_)
            return false;
        const size_t i = count_++ % limit_;
        if(put_)
            for(size_t w = written_; w < i + 1 && !written_.compare_exchange_weak(w, i + 1);) {}
        t.req.method = put_ ? "PUT" : "GET";
        t.req.bucket = url_.bucket;
        t.req.key = key(i);
        t.transfer = put_ ? Transfer::kUpload : Transfer::kDownload;
        t.len = size_;
        t.file = i;
        // Both ends of every object carry its number. That is enough to notice a GET that
        // delivered nothing or the wrong object, without reading all the data.
        const uint64_t want = put_ ? mark(i) : ~mark(i);
        memcpy(buf, &want, 8);
        memcpy(buf + size_ - 8, &want, 8);
        return true;
    }

    FinishAction finish(Task& t, const S3Response& r, char* buf) override
    {
        if(const std::string version = put_ ? createdVersion(r) : ""; !version.empty()) {
            const std::lock_guard lock(mutex_);
            versions_.push_back({t.req.key, version});
            throw Error("s3://" + url_.bucket + " keeps old versions of its objects, so the data of a benchmark would "
                "stay there after its objects are deleted. Use a bucket without versioning.");
        }
        uint64_t a, b;
        memcpy(&a, buf, 8);
        memcpy(&b, buf + size_ - 8, 8);
        if(a != mark(t.file) || b != mark(t.file))
            throw Error("GET " + t.req.key + " reported success but the data in the buffer is wrong");
        if(const double t1 = now(); t1 >= start_ && t1 < deadline_)
            bytes_ += size_;
        return FinishAction::kComplete;
    }

private:
    uint64_t mark(size_t i) const { return (seed_ ^ i) * 0x9E3779B97F4A7C15ull; }

    const S3Url url_;
    const size_t size_;
    const uint64_t seed_;
    std::atomic<size_t> limit_, count_{0}, written_{0};
    std::atomic<uint64_t> bytes_{0};
    bool put_ = true;
    std::mutex mutex_;
    std::vector<Version> versions_; // that uploads created although nobody expected any; guarded by mutex_
    std::atomic<double> start_{0}, deadline_{0};
};

// Deletes all objects, or exactly the known versions if there are any
struct DeleteSource : Source {
    const BenchSource& bench;
    const std::string bucket;
    const size_t count;
    std::atomic<size_t> i{0};
    DeleteSource(const BenchSource& b, const std::string& bucketName) :
        bench(b), bucket(bucketName), count(b.versions().empty() ? b.objects() : b.versions().size()) {}
    bool usesBuffers() const override { return false; }
    bool tolerate(const Task&, const S3Response&, const std::string& problem) override // the other objects still have to go
    {
        const std::lock_guard lock(mutex);
        if(failures++ == 0)
            firstProblem = problem;
        return true;
    }
    std::mutex mutex;
    size_t failures = 0;      // guarded by mutex, like the next one
    std::string firstProblem;
    bool next(size_t, Task& t, char*) override
    {
        const size_t n = i++;
        if(n >= count)
            return false;
        t.req.method = "DELETE";
        t.req.bucket = bucket;
        t.req.key = bench.key(n);
        if(!bench.versions().empty()) {
            t.req.key = bench.versions()[n].key;
            t.req.query = {{"versionId", bench.versions()[n].id}};
        }
        return true;
    }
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
        return strf("could not delete all of the %zu", source.count) + names + e.what();
    }
    if(source.failures)
        return strf("could not delete %zu of %zu", source.failures, source.count) + names + source.firstProblem;
    if(bench.objects() > source.count) // uploads whose answer never came, and with it the version
        return strf("there may be old versions of up to %zu", bench.objects() - source.count) + names +
            "their uploads were interrupted";
    return "";
}

struct Result {
    std::string name;
    double rate, p50, p99;                // bytes/s, ms
    double user, kernel, irq, process;    // cores
};

double percentile(std::vector<float>& v, double p)
{
    if(v.empty())
        return 0;
    const size_t i = std::min(v.size() - 1, size_t(p * double(v.size())));
    std::nth_element(v.begin(), v.begin() + long(i), v.end());
    return v[i] * 1000;
}

void row(const char* label, const std::vector<Result>& rs, int digits, double (*get)(const Result&))
{
    printf("%-26s", label);
    for(const auto& r : rs)
        printf("%12.*f", digits, get(r));
    printf("\n");
}

} // namespace

int runBench(const Options& opt)
{
    if(opt.args.size() != 1)
        throw Error("usage: verbs3 bench s3://bucket/prefix/ [--compare]");
    const S3Url url = parseS3Prefix(opt.args[0]);
    if(opt.partSize > MAX_TOKEN_BYTES || opt.partSize < 4096)
        throw Error("--part-size must be between 4 KiB and 4 GiB - 64 KiB");
    const double t0 = now();
    Session s(opt, opt.rdma || opt.compare);
    requireUnversionedBucket(*controlConnection(s), url.bucket);
    EngineConfig cfg;
    cfg.buffers = s.plan(opt, opt.partSize);
    cfg.verbose = opt.verbose;
    Engine engine(s.s3, cfg, s.rdma.get());
    engine.openConnections(url.bucket);
    printf("Endpoint: %zu path%s to the server, %d threads x %d requests, %s per request\n", s.s3.paths.size(),
        s.s3.paths.size() == 1 ? "" : "s", cfg.buffers.threads, cfg.buffers.concurrency, humanBytes(opt.partSize).c_str());
    fputs(s.about().c_str(), stdout);
    printf("Setup took %.2f s: %zu %sbuffers (%s%s), %zu connections\n", now() - t0, engine.slots(),
        s.rdma ? "registered " : "", humanBytes(cfg.buffers.bytes()).c_str(), engine.hugePages() ? ", huge pages" : "",
        engine.slots());
    printLimit(cfg.buffers);

    // Enough objects that no two requests share one, and at least 16 GiB so that it isn't one hot spot
    const size_t objects = std::max<size_t>(engine.slots() * 2, (16ull << 30) / opt.partSize);
    uint64_t seed;
    fillRandom(&seed, sizeof(seed));
    BenchSource source(url, objects, opt.partSize, seed);
    engine.fillBuffers();

    std::vector<Result> results;
    std::exception_ptr failure;
    try {
        for(const bool rdma : {true, false}) {
            if(!opt.compare && rdma != opt.rdma)
                continue;
            engine.useRdma(rdma);
            for(const bool put : {true, false}) {
                const std::string name = std::string(rdma ? "RDMA" : "TCP") + (put ? " PUT" : " GET");
                printf("%s for %.0f s...\n", name.c_str(), opt.duration);
                fflush(stdout);
                const Counters before = readCounters(s.nics);
                source.startPhase(put, opt.duration);
                Cpu a, b; // at the start and end of the measured window
                std::thread sampler([&] {
                    sleepUntil([&] { return source.start(); });
                    a = readCpu();
                    sleepUntil([&] { return source.deadline(); });
                    b = readCpu();
                });
                RunStats st;
                try {
                    st = engine.run(source);
                }
                catch(...) {
                    source.cancel();
                    sampler.join();
                    throw;
                }
                sampler.join();
                if(opt.verbose && !s.nics.empty())
                    printCounters(readCounters(s.nics) - before);
                printRetries(st.retries);
                results.push_back({name, double(source.bytesInTime()) / opt.duration, percentile(st.latencies, 0.5),
                    percentile(st.latencies, 0.99), (b.user - a.user) / opt.duration, (b.kernel - a.kernel) / opt.duration,
                    (b.irq - a.irq) / opt.duration, (b.process - a.process) / opt.duration});
            }
        }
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

    printf("\n%-26s", "");
    for(const auto& r : results)
        printf("%12s", r.name.c_str());
    printf("\n");
    row("Throughput (GB/s)", results, 2, [](const Result& r) { return r.rate / 1e9; });
    row("Throughput (Gb/s)", results, 1, [](const Result& r) { return r.rate * 8 / 1e9; });
    row("Latency p50 (ms)", results, 2, [](const Result& r) { return r.p50; });
    row("Latency p99 (ms)", results, 2, [](const Result& r) { return r.p99; });
    row("CPU cores, whole machine", results, 2, [](const Result& r) { return r.user + r.kernel + r.irq; });
    row("  user", results, 2, [](const Result& r) { return r.user; });
    row("  kernel", results, 2, [](const Result& r) { return r.kernel; });
    row("  interrupts", results, 2, [](const Result& r) { return r.irq; });
    row("CPU cores per 10 GB/s", results, 2,
        [](const Result& r) { return (r.user + r.kernel + r.irq) / (r.rate / 1e10); });
    row("CPU cores, verbs3 only", results, 2, [](const Result& r) { return r.process; });
    if(s.s3.endpoints[0].tls)
        printf("\nThe endpoint is HTTPS: the TCP payload was encrypted on the wire, the RDMA payload was not.\n");
    if(!leftOver.empty())
        throw Error(leftOver);
    return interrupted ? 130 : 0; // while deleting, which went on
}
