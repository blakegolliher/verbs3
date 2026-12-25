// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_PROTOCOL_H_
#define VERBS3_PROTOCOL_H_

#include <cstdint>
#include <string>

namespace verbs3 {

// What client and server tell each other about an RDMA transfer: the client's
// token and the server's reply. https://seaweedfs.com/docs/reference/s3_rdma/

// for payloads, the requests themselves always use TCP
enum class Transport { kTcp, kRdma };
const char* NameOf(Transport transport);

// the size field has 32 bits
inline constexpr uint64_t kMaxTokenBytes = (4ull << 30) - (64ull << 10);
inline constexpr uint32_t kDefaultDcKey = 0xffeeddcc;

struct TokenInfo {
  uint64_t addr = 0;
  uint32_t size = 0;
  uint32_t rkey = 0;
  uint16_t lid = 0;
  uint32_t dctn = 0;  // 24 bits
  std::string gid;    // 32 hex digits
};

std::string FormatToken(uint64_t addr, uint32_t size, uint32_t rkey,
                        uint16_t lid, uint32_t dctn, const uint8_t gid[16]);
// false, and out unchanged, if it isn't a token
bool DecodeToken(const std::string& token, TokenInfo& out);

// The meaning of the x-amz-rdma-reply header
enum class RdmaReply {
  kAbsent,    // no such header: this server knows nothing about RDMA
  kMoved,     // the data went by RDMA
  kDeclined,  // the server knows RDMA, but doesn't use it for this request
  kFailed,
};

RdmaReply ClassifyReply(const std::string& text);

}  // namespace verbs3

#endif  // VERBS3_PROTOCOL_H_
