// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 check: prove that object data really moves over RDMA, in both directions.
#include "check.h"

#include <cstdio>
#include <cstring>
#include <memory>

#include "buffer.h"
#include "cancel.h"
#include "commands.h"
#include "counters.h"
#include "ops.h"
#include "protocol.h"
#include "scratch.h"
#include "session.h"
#include "transfer.h"
#include "util.h"

namespace {

constexpr size_t SIZE = 1024 * 1024;
constexpr unsigned char PATTERN = 0xA5;
constexpr double DELETE_SECONDS = 30;

size_t firstDifference(const unsigned char* a, const unsigned char* b, size_t n)
{
    for(size_t i = 0; i < n; i++)
        if(a[i] != b[i])
            return i;
    return n;
}

// Empty if both are equal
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

class PathCheck {
public:
    PathCheck(const CheckTarget& t, size_t path) : target(t), conn(t.s3, path), nics{t.nics.at(conn.path().nic)}
    {
        conn.cancelOn(&interrupted);
        uint64_t id;
        fillRandom(&id, sizeof id);
        key = target.parent.key + strf("verbs3-check-%016llx", (unsigned long long)id);
        fillRandom(data.data(), SIZE);
    }

    CheckResult run()
    {
        try {
            if(uploadByRdma())
                downloadByRdma();
            if(stored)
                downloadByHttp();
        }
        catch(...) {
            deleteTestObject();
            throw;
        }
        deleteTestObject();
        return steps;
    }

private:
    bool uploadByRdma()
    {
        auto buffer = std::make_unique<TransferBuffer>(HUGE_PAGE, &target.rdma);
        memcpy(buffer->data(), data.data(), SIZE);
        const std::vector<PortCounters> before = readCounters(nics, target.sysfs);
        maybeStored = true; // also if there is never an answer
        const bool ok = moveByRdma("PUT", buffer);
        if(ok)
            checkCounters("NIC counters for the PUT", true, before);
        if(!stored)
            return false;
        // A server that ignored the token has stored an empty object, so ask for the size.
        const S3Response r = send("HEAD", NoPayload{});
        const std::string length = r.header("content-length");
        result(r.httpSucceeded() && length == std::to_string(SIZE), "HEAD shows the full size",
            r.httpSucceeded() ? length + " bytes" : r.error());
        return ok;
    }

    void downloadByRdma()
    {
        auto buffer = std::make_unique<TransferBuffer>(HUGE_PAGE, &target.rdma);
        memset(buffer->data(), PATTERN, SIZE);
        const std::vector<PortCounters> before = readCounters(nics, target.sysfs);
        if(!moveByRdma("GET", buffer))
            return;
        checkCounters("NIC counters for the GET", false, before);
        if(!resultOfComparison("RDMA download matches", reinterpret_cast<const unsigned char*>(buffer->data())))
            TransferBuffer::retire(std::move(buffer)); // the data may still be on its way
    }

    // The independent check of what the server stored
    void downloadByHttp()
    {
        std::vector<unsigned char> buffer(SIZE, PATTERN);
        const HttpDownload payload{buffer.data(), SIZE};
        const S3Response r = send("GET", payload);
        const std::string problem = payloadProblem(request("GET", payload), r);
        if(problem.empty())
            resultOfComparison("Plain HTTP download matches", buffer.data());
        else
            result(false, "Plain HTTP download matches", problem);
    }

    // Retires the buffer unless the request succeeded, because the server may still use it then.
    bool moveByRdma(const std::string& method, std::unique_ptr<TransferBuffer>& buffer)
    {
        const RdmaTransfer payload{buffer->token(SIZE, conn.path().nic), SIZE};
        showToken(payload.token, method == "PUT");
        std::string problem;
        try {
            const S3Response r = send(method, payload);
            problem = payloadProblem(request(method, payload), r);
            if(method == "PUT") {
                stored = r.httpSucceeded();
                version = createdVersion(r);
            }
        }
        catch(...) {
            TransferBuffer::retire(std::move(buffer));
            throw;
        }
        if(!problem.empty())
            TransferBuffer::retire(std::move(buffer));
        result(problem.empty(), method + " 1 MiB over RDMA", problem);
        return problem.empty();
    }

    S3Request request(const std::string& method, const Payload& payload) const
    {
        S3Request r;
        r.method = method;
        r.bucket = target.parent.bucket;
        r.key = key;
        r.payload = payload;
        return r;
    }

    S3Response send(const std::string& method, const Payload& payload)
    {
        const S3Request req = request(method, payload);
        S3Response r = conn.run(req);
        if(target.verbose > 1)
            printf("\n%s%s%s\n", r.requestHead.c_str(), r.responseHead.c_str(), r.body.c_str());
        else if(target.verbose)
            printf("        %s %s: HTTP %ld from %s in %.2f ms, x-amz-rdma-reply='%s', "
                   "x-amz-rdma-bytes-transferred='%s'\n", method.c_str(), key.c_str(), r.status, r.serverIp.c_str(),
                r.seconds * 1000, r.header("x-amz-rdma-reply").c_str(),
                r.header("x-amz-rdma-bytes-transferred").c_str());
        if(conn.cancelled() && !r.httpSucceeded())
            throw Interrupted();
        return r;
    }

    void deleteTestObject() noexcept
    {
        if(!maybeStored)
            return;
        std::string problem;
        try {
            S3Conn c(target.s3, 0); // another one, which goes on after Ctrl-C
            c.cancelAt(now() + DELETE_SECONDS);
            problem = deleteObject(c, target.parent.bucket, key, version);
        }
        catch(const std::exception& e) {
            problem = e.what();
        }
        if(!problem.empty())
            printf("  note  could not delete the test object s3://%s/%s: %s\n", target.parent.bucket.c_str(),
                key.c_str(), problem.c_str());
    }

    void result(bool ok, const std::string& what, const std::string& detail)
    {
        print(ok ? "PASS" : "FAIL", what, detail);
        if(!ok)
            steps.failed++;
    }

    static void print(const char* verdict, const std::string& what, const std::string& detail)
    {
        printf("  %-4s  %-34s %s\n", verdict, what.c_str(), detail.c_str());
        fflush(stdout);
    }

    bool resultOfComparison(const std::string& what, const unsigned char* got)
    {
        const std::string difference = compare(got, data.data());
        result(difference.empty(), what, difference.empty() ? "all bytes identical" : difference);
        return difference.empty();
    }

    void showToken(const std::string& token, bool put) const
    {
        TokenInfo t;
        if(!target.verbose)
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
    void checkCounters(const char* what, bool put, const std::vector<PortCounters>& before)
    {
        const std::vector<PortChanges> changes = changesBetween(before, readCounters(nics, target.sysfs));
        const auto increase = [&](const char* name) {
            const auto& by = changes.at(0).by; // of the only NIC
            const auto found = by.find(name);
            return found == by.end() ? std::nullopt : found->second;
        };
        // When the server is on this very NIC (local tests), all data counts as received only.
        const char* moved = put && conn.path().ip != nics[0].ipv4 ? "port_xmit_data" : "port_rcv_data";
        const char* operations = put ? "rx_read_requests" : "rx_write_requests";
        const std::optional<uint64_t> bytes = increase(moved), count = increase(operations);
        if(!bytes || !count) {
            print("n/a", what, std::string("this NIC doesn't tell: ") + (bytes ? operations : moved));
            steps.unknown++;
            return;
        }
        result(*bytes >= SIZE && *count > 0, what,
            strf("%s +%s, %s +%llu%s", moved, humanBytes(*bytes).c_str(), operations, (unsigned long long)*count,
                *bytes > 2 * SIZE ? "  (includes other traffic on this port)" : ""));
    }

    const CheckTarget& target;
    S3Conn conn;
    const std::vector<Nic> nics; // only the one that this path uses
    std::string key;
    std::vector<unsigned char> data = std::vector<unsigned char>(SIZE);
    bool maybeStored = false; // an upload was sent
    bool stored = false;      // the server says so
    std::string version;
    CheckResult steps;
};

} // namespace

CheckResult checkPath(const CheckTarget& target, size_t path)
{
    return PathCheck(target, path).run();
}

int runCheck(const Options& opt)
{
    if(opt.args.size() != 1)
        throw Error("usage: verbs3 check s3://bucket/prefix/");
    const S3Url url = parseS3Prefix(opt.args[0]);
    const Session session(opt, true);
    fputs(session.about().c_str(), stdout);
    requireUnversionedBucket(*controlConnection(session), url.bucket);

    const CheckTarget target{session.s3, session.nics, *session.rdma, url, opt.verbose, "/sys"};
    size_t bad = 0, unconfirmed = 0;
    const size_t n = session.s3.paths.size();
    for(size_t i = 0; i < n; i++) {
        throwIfInterrupted();
        const Path& p = session.s3.paths[i];
        const Endpoint& e = session.s3.endpoints[p.endpoint];
        printf("\nPath %zu of %zu: %s://%s at %s, through %s\n", i + 1, n, e.tls ? "https" : "http",
            e.authority().c_str(), p.ip.c_str(), session.nics[p.nic].ibdev.c_str());
        const CheckResult steps = checkPath(target, i);
        bad += steps.failed > 0;
        unconfirmed += steps.unknown > 0;
    }
    if(bad)
        printf("\nRDMA is NOT working%s.\n", bad == n ? "" : strf(" on %zu of %zu paths", bad, n).c_str());
    else
        printf("\nRDMA works in both directions%s.%s\n", n == 1 ? "" : strf(" on all %zu paths", n).c_str(),
            unconfirmed ? " All data arrived, but there are no NIC counters that confirm how." : "");
    return bad ? 1 : 0;
}
