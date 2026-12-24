// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What happens when the server uses a token after its buffer was deregistered? That is what a server
// does that is still busy with a request we gave up on.
//   revoked_test s3://bucket/prefix/
// The memory must stay untouched, and other requests on the same NIC must go on working.
//
// Deregistering alone doesn't achieve that: registering the same memory again usually gets the same key,
// and then the old token is valid again. So the engine moves to a new address, registers that first, and
// never uses the old address again. This test does the same.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "options.h"
#include "util.h"

int main(int argc, char** argv)
try {
    constexpr size_t SIZE = 4 << 20;
    const Options opt;
    const S3Url url = parseS3Prefix(argc > 1 ? argv[1] : "");
    const Session s(opt, true);
    S3Conn conn(s.s3, 0);
    char* data = (char*)aligned_alloc(4096, SIZE);
    fillRandom(data, SIZE);
    const auto dataReg = s.rdma->registerBuffer(data, SIZE);
    int failures = 0;
    auto check = [&](bool ok, const char* what, const std::string& detail) {
        printf("  %s  %s %s\n", ok ? "ok  " : "FAIL", what, detail.c_str());
        failures += !ok;
    };
    auto run = [&](const char* method, const char* key, const char* token) {
        S3Request r;
        r.method = method;
        r.bucket = url.bucket;
        r.key = url.key + key;
        r.rdmaToken = token;
        r.payloadLen = SIZE;
        return conn.run(r);
    };
    const size_t nic = conn.path().nic;
    {
        const std::string t = dataReg->token(0, SIZE, nic);
        const std::string p = rdmaProblem(run("PUT", "revoked", t.c_str()), true, SIZE);
        check(p.empty(), "upload", p);
    }
    auto stamped = [] {
        char* p = (char*)aligned_alloc(4096, SIZE); // never freed, so that no address is used twice
        memset(p, 0x5a, SIZE);
        return p;
    };
    auto changed = [](const char* p) {
        size_t n = 0;
        for(size_t i = 0; i < SIZE; i++)
            n += p[i] != 0x5a;
        return n ? std::to_string(n) + " bytes changed" : "";
    };
    {
        char* p = stamped();
        TokenInfo a, b;
        for(TokenInfo* t : {&a, &b})
            decodeToken(s.rdma->registerBuffer(p, SIZE)->token(0, SIZE, nic), *t);
        printf("  note  registering the same memory twice gave the keys 0x%x and 0x%x\n", a.rkey, b.rkey);
    }
    char* old = stamped();
    auto oldReg = s.rdma->registerBuffer(old, SIZE);
    for(int round = 1; round <= 5; round++) {
        printf("round %d\n", round);
        const std::string stale = oldReg->token(0, SIZE, nic);
        char* fresh = stamped();
        auto freshReg = s.rdma->registerBuffer(fresh, SIZE);
        oldReg.reset();

        double t0 = now();
        const S3Response r = run("GET", "revoked", stale.c_str());
        printf("  note  download with a revoked token: HTTP %ld, x-amz-rdma-reply %s (%.3f s)\n", r.status,
            r.header("x-amz-rdma-reply").c_str(), now() - t0); // may claim success, see src/arrival.h
        check(changed(old).empty(), "the old buffer is untouched", changed(old));
        check(changed(fresh).empty(), "the new buffer is untouched", changed(fresh));
        std::string p = rdmaProblem(run("PUT", "revoked-put", stale.c_str()), true, SIZE);
        check(!p.empty(), "upload with a revoked token fails:", p);

        t0 = now();
        p = rdmaProblem(run("GET", "revoked", freshReg->token(0, SIZE, nic).c_str()), false, SIZE);
        check(p.empty() && !memcmp(data, fresh, SIZE), "the next download works", p + strf(" (%.3f s)", now() - t0));
        old = fresh;
        memset(old, 0x5a, SIZE);
        oldReg = std::move(freshReg);
    }
    run("DELETE", "revoked-put", nullptr);
    run("DELETE", "revoked", nullptr);
    printf(failures ? "%d FAILED\n" : "ALL PASSED\n", failures);
    return failures != 0;
}
catch(const std::exception& e) {
    fprintf(stderr, "revoked_test: %s\n", e.what());
    return 1;
}
