// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Make some of the server's RDMA operations fail, and see that the engine notices every time.
//   faults_test s3://bucket/prefix/
// One request in five gets a token that claims the whole buffer although only a part of it, or nothing, is
// registered. The server can then move only that part. All data is compared byte for byte at the end.
#include <cstdio>
#include <cstring>

#include "engine.h"
#include "options.h"
#include "util.h"

static constexpr size_t OBJECT = 3 << 20, OBJECTS = 400;
static std::atomic<int> requests{0}, sabotaged{0};

class FaultyBuffer : public RdmaBuffer {
public:
    FaultyBuffer(Rdma& real, char* buf, uint64_t size) : good_(real.registerBuffer(buf, size))
    {
        // Partial registrations of the same memory: all but the last page, one half, a single page, nothing
        for(const uint64_t part : {OBJECT - 4096, OBJECT / 2, size_t(4096), size_t(4096)})
            bad_.push_back({part, real.registerBuffer(buf, part)});
        revoked_ = bad_.back().second->token(0, 4096, 0);
        bad_.back().second.reset();
    }
    std::string token(uint64_t offset, uint64_t size, size_t nic) override
    {
        const int n = requests++;
        if(n % 5 != 2)
            return good_->token(offset, size, nic);
        const auto& [part, reg] = bad_[size_t(sabotaged++) % bad_.size()];
        TokenInfo i;
        uint8_t gid[16];
        decodeToken(reg ? reg->token(0, part, nic) : revoked_, i);
        for(int k = 0; k < 16; k++)
            sscanf(i.gid.c_str() + 2 * k, "%2hhx", gid + k);
        return formatToken(i.addr, uint32_t(size), i.rkey, uint16_t(i.lid), i.dctn, gid);
    }

private:
    std::unique_ptr<RdmaBuffer> good_;
    std::vector<std::pair<uint64_t, std::unique_ptr<RdmaBuffer>>> bad_;
    std::string revoked_;
};

struct FaultyRdma : Rdma {
    Rdma& real;
    explicit FaultyRdma(Rdma& r) : real(r) {}
    std::unique_ptr<RdmaBuffer> registerBuffer(void* buf, uint64_t size) override
    {
        return std::make_unique<FaultyBuffer>(real, (char*)buf, size);
    }
    std::string describe() const override { return "faulty " + real.describe(); }
};

struct Objects : Source {
    S3Url url;
    const char* method = "PUT";
    std::vector<char> data = std::vector<char>(OBJECT + OBJECTS * 8); // object i starts at byte 8 * i
    std::atomic<size_t> count{0}, wrong{0};
    bool next(size_t, Task& t, char* buf) override
    {
        const size_t i = count++;
        if(i >= OBJECTS)
            return false;
        t.req.method = method;
        t.req.bucket = url.bucket;
        t.req.key = url.key + "faults/" + std::to_string(i);
        t.len = strcmp(method, "DELETE") ? OBJECT : 0;
        t.file = i;
        t.attempts = 20; // enough to get through all the faults
        if(*method == 'P')
            memcpy(buf, &data[8 * i], OBJECT);
        return true;
    }
    bool finish(Task& t, const S3Response&, char* buf) override
    {
        if(*method == 'G' && memcmp(buf, &data[8 * t.file], OBJECT))
            wrong++;
        return false;
    }
};

int main(int argc, char** argv)
try {
    const Options opt;
    const Session s(opt, true);
    FaultyRdma faulty(*s.rdma);
    Engine engine(s.s3, {4, 8, OBJECT, 0}, &faulty);
    Objects o;
    o.url = parseS3Prefix(argc > 1 ? argv[1] : "");
    fillRandom(o.data.data(), o.data.size());
    bool ok = true;
    for(const char* m : {"PUT", "GET", "DELETE"}) {
        o.method = m;
        o.count = 0;
        requests = sabotaged = 0;
        engine.useRdma(*m == 'D' ? nullptr : &faulty);
        const RunStats st = engine.run(o);
        if(*m == 'D')
            continue;
        const bool noticed = st.retries >= uint64_t(sabotaged) && sabotaged > 0;
        ok = ok && noticed;
        printf("  %s  %s: %d requests, %d sabotaged, %llu retried\n", noticed ? "ok  " : "FAIL", m, requests.load(),
            sabotaged.load(), (unsigned long long)st.retries);
    }
    ok = ok && !o.wrong;
    printf("  %s  %zu of %zu objects are wrong\n", o.wrong ? "FAIL" : "ok  ", o.wrong.load(), OBJECTS);
    puts(ok ? "ALL PASSED" : "FAILED");
    return !ok;
}
catch(const std::exception& e) {
    fprintf(stderr, "faults_test: %s\n", e.what());
    return 1;
}
