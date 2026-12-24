// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 check: prove that object data really moves over RDMA, in both directions.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "nic.h"
#include "options.h"
#include "rdma.h"
#include "s3.h"
#include "util.h"

namespace {

constexpr size_t SIZE = 1024 * 1024;
constexpr unsigned char PATTERN = 0xA5;

struct Check {
    const Options& opt;
    const std::vector<Nic> nics; // the one that this path uses
    S3Conn& conn;
    int failures = 0;

    void result(bool ok, const std::string& what, const std::string& detail)
    {
        printf("  %s  %-34s %s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.c_str());
        fflush(stdout);
        failures += !ok;
    }

    S3Response run(const S3Request& req)
    {
        S3Response r = conn.run(req);
        if(opt.verbose > 1)
            printf("\n%s%s%s\n", r.requestHead.c_str(), r.responseHead.c_str(), r.body.c_str());
        else if(opt.verbose)
            printf("        %s %s: HTTP %ld from %s in %.2f ms, x-amz-rdma-reply='%s', "
                   "x-amz-rdma-bytes-transferred='%s'\n", req.method.c_str(), req.key.c_str(), r.status,
                r.serverIp.c_str(), r.seconds * 1000, r.header("x-amz-rdma-reply").c_str(),
                r.header("x-amz-rdma-bytes-transferred").c_str());
        return r;
    }

    void showToken(const std::string& token, bool put)
    {
        TokenInfo t;
        if(!opt.verbose)
            return;
        if(decodeToken(token, t))
            printf("        token: address 0x%llx, length %llu, rkey 0x%x, LID %u, DCT number 0x%x, GID %s\n",
                (unsigned long long)t.addr, (unsigned long long)t.size, t.rkey, t.lid, t.dctn, t.gid.c_str());
        else
            printf("        token (not in the documented format): %s\n", token.c_str());
        printf("        the server is expected to issue RDMA %s (inferred from the protocol)\n",
            put ? "READ, pulling from our buffer" : "WRITE, pushing into our buffer");
    }

    // Did the NIC move about SIZE bytes in the direction that this operation needs?
    void counters(const char* what, bool put, const Counters& before)
    {
        Counters d = readCounters(nics) - before;
        // When the server is on this very NIC (local tests), all data counts as received only.
        const char* data = put && conn.path().ip != nics[0].ipv4 ? "port_xmit_data" : "port_rcv_data";
        const char* ops = put ? "rx_read_requests" : "rx_write_requests";
        result(d[data] >= SIZE && d[ops] > 0, what,
            strf("%s +%s, %s +%llu%s", data, humanBytes(d[data]).c_str(), ops, (unsigned long long)d[ops],
                d[data] > 2 * SIZE ? "  (includes other traffic on this port)" : ""));
    }
};

size_t firstDifference(const unsigned char* a, const unsigned char* b, size_t n)
{
    for(size_t i = 0; i < n; i++)
        if(a[i] != b[i])
            return i;
    return n;
}

std::string compare(const unsigned char* got, const unsigned char* want)
{
    const size_t at = firstDifference(got, want, SIZE);
    if(at == SIZE)
        return "";
    size_t untouched = 0;
    for(size_t i = 0; i < SIZE; i++)
        untouched += got[i] == PATTERN;
    if(untouched == SIZE)
        return "NO DATA ARRIVED: the server reported success but never wrote to our buffer. "
               "Check that client and server use the same RoCE MTU.";
    return strf("data differs from byte %zu on", at);
}

// Upload, check and download one object over one path. Prints every step.
int checkPath(const Options& opt, const Session& session, size_t path, const S3Url& url)
{
    S3Conn conn(session.s3, path);
    const size_t nic = conn.path().nic;
    Check c{opt, {session.nics[nic]}, conn, 0};
    Rdma& rdma = *session.rdma;

    using Buffer = std::unique_ptr<unsigned char, decltype(&free)>;
    const Buffer src((unsigned char*)aligned_alloc(4096, SIZE), free);
    const Buffer dst((unsigned char*)aligned_alloc(4096, SIZE), free);
    fillRandom(src.get(), SIZE);
    const auto srcReg = rdma.registerBuffer(src.get(), SIZE), dstReg = rdma.registerBuffer(dst.get(), SIZE);

    uint64_t id;
    fillRandom(&id, sizeof(id));
    S3Request base;
    base.bucket = url.bucket;
    base.key = url.key + strf("verbs3-check-%016llx", (unsigned long long)id);

    // 1. Upload over RDMA
    bool stored = false, putOk = false;
    {
        const Counters before = readCounters(c.nics);
        const std::string token = srcReg->token(0, SIZE, nic);
        c.showToken(token, true);
        S3Request put = base;
        put.method = "PUT";
        put.payload = RdmaTransfer{token, SIZE};
        const S3Response r = c.run(put);
        const std::string problem = payloadProblem(put, r);
        stored = r.httpSucceeded();
        putOk = problem.empty();
        c.result(problem.empty(), "PUT 1 MiB over RDMA", problem.empty() ? "" : problem);
        if(problem.empty())
            c.counters("NIC counters for the PUT", true, before);
    }

    // 2. A server that ignored the token has stored an empty object, so ask for the size.
    S3Request head = base;
    head.method = "HEAD";
    if(stored) {
        const S3Response r = c.run(head);
        const std::string len = r.header("content-length");
        c.result(r.httpSucceeded() && len == std::to_string(SIZE), "HEAD shows the full size",
            r.httpSucceeded() ? len + " bytes" : r.error());
    }

    // 3. Download over RDMA into a buffer with a known pattern
    if(putOk) {
        memset(dst.get(), PATTERN, SIZE);
        const Counters before = readCounters(c.nics);
        const std::string token = dstReg->token(0, SIZE, nic);
        c.showToken(token, false);
        S3Request get = base;
        get.method = "GET";
        get.payload = RdmaTransfer{token, SIZE};
        const S3Response r = c.run(get);
        const std::string problem = payloadProblem(get, r);
        c.result(problem.empty(), "GET 1 MiB over RDMA", problem);
        if(problem.empty()) {
            c.counters("NIC counters for the GET", false, before);
            const std::string diff = compare(dst.get(), src.get());
            c.result(diff.empty(), "RDMA download matches", diff.empty() ? "all bytes identical" : diff);
        }
    }

    // 4. Download again over plain HTTP. This is the independent check of what the server stored.
    if(stored) {
        const auto tcp = std::make_unique<unsigned char[]>(SIZE);
        memset(tcp.get(), PATTERN, SIZE);
        S3Request get = base;
        get.method = "GET";
        get.payload = HttpDownload{tcp.get(), SIZE};
        const S3Response r = c.run(get);
        std::string diff = payloadProblem(get, r);
        if(diff.empty())
            diff = compare(tcp.get(), src.get());
        c.result(diff.empty(), "Plain HTTP download matches", diff.empty() ? "all bytes identical" : diff);

        S3Request del = base;
        del.method = "DELETE";
        if(const S3Response d = c.run(del); !d.httpSucceeded())
            printf("  note  could not delete the test object: %s\n", d.error().c_str());
    }
    return c.failures;
}

} // namespace

int runCheck(const Options& opt)
{
    if(opt.args.size() != 1)
        throw Error("usage: verbs3 check s3://bucket/prefix/");
    const S3Url url = parseS3Prefix(opt.args[0]);
    const Session session(opt, true);
    fputs(session.about().c_str(), stdout);

    size_t bad = 0;
    const size_t n = session.s3.paths.size();
    for(size_t i = 0; i < n && !interrupted; i++) {
        const Path& p = session.s3.paths[i];
        const Endpoint& e = session.s3.endpoints[p.endpoint];
        printf("\nPath %zu of %zu: %s://%s at %s, through %s\n", i + 1, n, e.tls ? "https" : "http",
            e.authority().c_str(), p.ip.c_str(), session.nics[p.nic].ibdev.c_str());
        bad += checkPath(opt, session, i, url) > 0;
    }
    if(interrupted)
        throw Error("interrupted");
    if(bad)
        printf("\nRDMA is NOT working%s.\n", bad == n ? "" : strf(" on %zu of %zu paths", bad, n).c_str());
    else
        printf("\nRDMA works in both directions%s.\n", n == 1 ? "" : strf(" on all %zu paths", n).c_str());
    return bad ? 1 : 0;
}
