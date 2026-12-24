// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Tests that need neither a NIC nor a server.
#include <cstdio>
#include <cstring>
#include <vector>

#include "arrival.h"
#include "protocol.h"
#include "s3.h"
#include "util.h"

static int failures = 0;

static void equal(const char* what, const std::string& got, const std::string& want)
{
    const bool ok = got == want;
    failures += !ok;
    printf("%s  %s%s\n", ok ? "ok  " : "FAIL", what, ok ? "" : ("\n      got  " + got + "\n      want " + want).c_str());
}
static void equal(const char* what, uint64_t got, uint64_t want) { equal(what, std::to_string(got), std::to_string(want)); }

int main()
{
    // Every field and every byte has a different value, so that nothing can be swapped unnoticed.
    const uint8_t gid1[16] = {0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef};
    equal("token, all fields", formatToken(0x1a2b3c4d5e6f7081, 0x92a3b4c5, 0xd6f80919, 0x2a3c, 0x4b5d6e, gid1),
        "1a2b3c4d5e6f7081:92a3b4c5:d6f80919:2a3c:4b5d6e:1:e0e1e2e3e4e5e6e7e8e9eaebecedeeef");
    // RoCE: LID 0 and an IPv4-mapped GID (192.0.2.5). Short values keep their leading zeros.
    const uint8_t gid2[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 0, 2, 5};
    equal("token, RoCE", formatToken(0x7f8cd8e00000, 0x100000, 0xabc, 0, 0x9, gid2),
        "00007f8cd8e00000:00100000:00000abc:0000:000009:1:00000000000000000000ffffc0000205");
    // Largest values: no field may grow.
    uint8_t gid3[16];
    memset(gid3, 0xff, sizeof(gid3));
    equal("token, largest values", formatToken(UINT64_MAX, uint32_t(MAX_TOKEN_BYTES), UINT32_MAX, UINT16_MAX, 0xffffff, gid3),
        "ffffffffffffffff:ffff0000:ffffffff:ffff:ffffff:1:ffffffffffffffffffffffffffffffff");

    TokenInfo t;
    equal("decode accepts a token", decodeToken(formatToken(0x7f8cd8e00000, 0x100000, 0xabc, 7, 0x9, gid2), t), true);
    equal("decode, address", t.addr, 0x7f8cd8e00000);
    equal("decode, size", t.size, 0x100000);
    equal("decode, key", t.rkey, 0xabc);
    equal("decode, LID", t.lid, 7);
    equal("decode, DCT number", t.dctn, 9);
    equal("decode, GID", t.gid, "00000000000000000000ffffc0000205");
    equal("decode rejects other text", decodeToken("hello", t), false);

    equal("decode rejects a short field", decodeToken("7f8cd8e00000:00100000:00000abc:0000:000009:1:" + std::string(32, '0'), t), false);

    equal("reply absent", classifyReply("") == RdmaReply::Absent, true);
    for(const char* s : {"200", "204", "206"})
        equal("reply of a success", classifyReply(s) == RdmaReply::Moved, true);
    equal("reply 501", classifyReply("501") == RdmaReply::Declined, true);
    for(const char* s : {"200xyz", "500", "0", "x"})
        equal("reply of a failure", classifyReply(s) == RdmaReply::Failed, true);

    // The example "GET Object" of AWS's documentation of Signature Version 4, with its published result
    S3Config aws;
    aws.region = "us-east-1";
    aws.accessKey = "AKIAIOSFODNN7EXAMPLE";
    aws.secretKey = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
    SigningKey cache;
    const std::string none = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"; // SHA-256 of nothing
    const std::string auth = authorization(aws, cache, "GET", "/test.txt", "", {{"host", "examplebucket.s3.amazonaws.com"},
        {"range", "bytes=0-9"}, {"x-amz-content-sha256", none}, {"x-amz-date", "20130524T000000Z"}});
    equal("signature of AWS's example", auth.substr(auth.rfind('=') + 1),
        "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");

    // When can a transfer be trusted?
    auto response = [](long status, const char* reply, const char* bytes) {
        S3Response r;
        r.status = status;
        if(*reply)
            r.headers["x-amz-rdma-reply"] = reply;
        if(*bytes)
            r.headers["x-amz-rdma-bytes-transferred"] = bytes;
        return r;
    };
    auto accepted = [](const S3Response& r, bool put) { return rdmaProblem(r, put, 4096).empty(); };
    equal("GET confirmed", accepted(response(200, "200", "4096"), false), true);
    equal("GET without a byte count", accepted(response(200, "200", ""), false), false);
    equal("GET with too few bytes", accepted(response(200, "200", "4095"), false), false);
    equal("PUT without a byte count", accepted(response(200, "200", ""), true), true);
    equal("PUT with too few bytes", accepted(response(200, "200", "0"), true), false);
    equal("token ignored", accepted(response(200, "", ""), true), false);
    equal("declined behind HTTP 200", accepted(response(200, "501", ""), true), false);
    equal("HTTP error", accepted(response(500, "200", "4096"), false), false);

    // Every lost packet must be found, wherever it starts. Packets are 1, 2 or 4 KiB.
    std::vector<char> data(1 << 20), buf(1 << 20);
    fillRandom(data.data(), data.size());
    size_t missed = 0, falseAlarms = 0;
    for(const size_t len : {size_t(9), size_t(4095), size_t(4096), size_t(100001), data.size()}) {
        const uint64_t seed = stampBuffer(buf.data(), len);
        missed += missingBlocks(buf.data(), len, seed) == 0; // nothing arrived
        memcpy(buf.data(), data.data(), len);
        falseAlarms += missingBlocks(buf.data(), len, seed) != 0;
    }
    for(const size_t packet : {1024, 2048, 4096})
        for(size_t start = 0; start + packet <= data.size(); start += start % 3 ? 7912 : 4096) {
            const uint64_t seed = stampBuffer(buf.data(), buf.size());
            memcpy(buf.data(), data.data(), start);
            memcpy(buf.data() + start + packet, data.data() + start + packet, buf.size() - start - packet);
            missed += missingBlocks(buf.data(), buf.size(), seed) == 0;
        }
    // Lengths around the block size, where stamps could get short or overlap
    for(int i = 0; i < 300000; i++) {
        const size_t len = i % 2 ? 1016 + size_t(i) % 24 : 8 + size_t(i) % 24, at = size_t(i) * 8 % (data.size() - len);
        const uint64_t seed = stampBuffer(buf.data(), len);
        missed += missingBlocks(buf.data(), len, seed) == 0;
        memcpy(buf.data(), &data[at], len);
        falseAlarms += missingBlocks(buf.data(), len, seed) != 0;
    }
    equal("lost data that wasn't noticed", missed, 0);
    equal("complete data that was rejected", falseAlarms, 0);

    equal("size with a unit", parseSize("16M"), 16 << 20);
    equal("size with a long unit", parseSize("16MiB"), 16 << 20);
    equal("URI encoding of a key", uriEncode("a b/ü+%~", true), "a%20b/%C3%BC%2B%25~");
    equal("URI encoding of a query value", uriEncode("a/b", false), "a%2Fb");
    equal("XML value", xmlValue("<A><Code>NoSuchKey</Code></A>", "Code"), "NoSuchKey");

    printf(failures ? "%d FAILED\n" : "ALL PASSED\n", failures);
    return failures != 0;
}
