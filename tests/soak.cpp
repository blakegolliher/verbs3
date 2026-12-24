// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Mixed uploads and downloads for a long time, with every byte verified.
//   soak_test s3://bucket/prefix/ <seconds> [nics]
// Every slot owns some objects. It keeps overwriting them with new contents and reading random ranges
// back, so stale, misplaced and missing data are all noticed. Sizes go from 1 byte to 16 MiB.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>

#include "engine.h"
#include "options.h"
#include "util.h"

static constexpr size_t MAX = 16 << 20, PER_SLOT = 3, POOL = 256 << 20;

struct Soak : Source {
    struct Object {
        size_t size = 0;
        uint64_t version = 0; // decides the contents
    };
    S3Url url;
    double until = 0, nextReport = 0, started = now();
    bool cleaning = false;
    std::vector<Object> objects;
    std::vector<std::mt19937_64> random; // one per slot
    std::vector<char> pool = std::vector<char>(POOL + MAX);
    std::atomic<uint64_t> version{1}, puts{0}, gets{0}, putBytes{0}, getBytes{0}, wrong{0};
    std::mutex mutex;

    const char* contents(const Object& o) const { return &pool[o.version * 1000003 * 8 % POOL]; }

    bool next(size_t slot, Task& t, char*) override
    {
        if(now() >= until || wrong)
            return false;
        auto& rng = random[slot];
        const size_t i = slot * PER_SLOT + rng() % PER_SLOT;
        Object& o = objects[i];
        t.file = i;
        t.req.bucket = url.bucket;
        t.req.key = url.key + "soak/" + std::to_string(i);
        if(!o.size || rng() % 2) {
            o.size = rng() % 4 ? 1 + rng() % MAX : 1 + rng() % 65536;
            o.version = version++;
            t.req.method = "PUT";
            t.len = o.size;
        }
        else {
            t.req.method = "GET";
            t.offset = rng() % 2 ? rng() % o.size : 0;
            t.len = 1 + rng() % (o.size - t.offset);
            t.req.headers = {{"Range", "bytes=" + std::to_string(t.offset) + "-" + std::to_string(t.offset + t.len - 1)}};
        }
        return true;
    }
    bool needsFill(const Task& t) override { return t.req.method == "PUT"; }
    void fill(Task& t, char* buf, S3Conn&) override { memcpy(buf, contents(objects[t.file]), t.len); }
    bool finish(Task& t, const S3Response&, char*) override { return t.len > 0; }
    void drain(Task& t, char* buf, S3Conn&) override
    {
        const bool put = t.req.method == "PUT";
        if(!put && memcmp(buf, contents(objects[t.file]) + t.offset, t.len)) {
            wrong++;
            throw Error("WRONG DATA in " + t.req.key + strf(", offset %llu, length %llu", (unsigned long long)t.offset,
                (unsigned long long)t.len));
        }
        (put ? puts : gets)++;
        (put ? putBytes : getBytes) += t.len;
        const std::lock_guard lock(mutex);
        if(now() >= nextReport) {
            nextReport = now() + 60;
            report();
        }
    }
    void report() const
    {
        printf("%5.0f s: %llu uploads (%s), %llu downloads verified (%s), %llu wrong\n", now() - started,
            (unsigned long long)puts, humanBytes(putBytes).c_str(), (unsigned long long)gets, humanBytes(getBytes).c_str(),
            (unsigned long long)wrong);
        fflush(stdout);
    }
};

struct Delete : Source {
    const Soak& soak;
    std::atomic<size_t> i{0};
    explicit Delete(const Soak& s) : soak(s) {}
    bool next(size_t, Task& t, char*) override
    {
        const size_t n = i++;
        t.req.method = "DELETE";
        t.req.bucket = soak.url.bucket;
        t.req.key = soak.url.key + "soak/" + std::to_string(n);
        return n < soak.objects.size();
    }
};

int main(int argc, char** argv)
try {
    installSignalHandlers();
    Options opt;
    if(argc > 3)
        opt.nics = argv[3];
    const Session s(opt, true);
    fputs(s.about().c_str(), stdout);
    Engine engine(s.s3, {8, 16, MAX, 0}, s.rdma.get());
    Soak soak;
    soak.url = parseS3Prefix(argc > 1 ? argv[1] : "");
    soak.objects.resize(engine.slots() * PER_SLOT);
    for(size_t i = 0; i < engine.slots(); i++)
        soak.random.emplace_back(i + 1);
    fillRandom(soak.pool.data(), soak.pool.size());
    engine.connect(soak.url.bucket);
    const Counters before = readCounters(s.nics);
    soak.until = now() + (argc > 2 ? atof(argv[2]) : 60);
    std::string error;
    RunStats st;
    try {
        st = engine.run(soak);
    }
    catch(const Error& e) {
        error = e.what();
    }
    soak.report();
    printRetries(st);
    printCounters(readCounters(s.nics) - before);
    interrupted = 0;
    engine.useRdma(nullptr);
    Delete del(soak);
    engine.run(del);
    printf("%s\n", error.empty() ? "ALL PASSED" : ("FAILED: " + error).c_str());
    return !error.empty();
}
catch(const std::exception& e) {
    fprintf(stderr, "soak_test: %s\n", e.what());
    return 1;
}
