// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstdint>
#include <string>

// What client and server tell each other about an RDMA transfer: the client's token and the server's reply.
// https://seaweedfs.com/docs/reference/s3_rdma/

enum class Transport { kTcp, kRdma }; // for payloads, the requests themselves always use TCP
const char* nameOf(Transport transport);

inline constexpr uint64_t MAX_TOKEN_BYTES = (4ull << 30) - (64ull << 10); // the size field has 32 bits
inline constexpr uint32_t DEFAULT_DC_KEY = 0xffeeddcc;

struct TokenInfo {
    uint64_t addr = 0;
    uint32_t size = 0;
    uint32_t rkey = 0;
    uint16_t lid = 0;
    uint32_t dctn = 0; // 24 bits
    std::string gid;   // 32 hex digits
};

std::string formatToken(uint64_t addr, uint32_t size, uint32_t rkey, uint16_t lid, uint32_t dctn,
                        const uint8_t gid[16]);
bool decodeToken(const std::string& token, TokenInfo& out); // false, and out unchanged, if it isn't a token

// The meaning of the x-amz-rdma-reply header
enum class RdmaReply {
    Absent,   // no such header: this server knows nothing about RDMA
    Moved,    // the data went by RDMA
    Declined, // the server knows RDMA, but doesn't use it for this request
    Failed,
};

RdmaReply classifyReply(const std::string& text);
