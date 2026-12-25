// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What client and server tell each other about an RDMA transfer: the client's
// token and the server's reply. https://seaweedfs.com/docs/reference/s3_rdma/
#ifndef VERBS3_PROTOCOL_H_
#define VERBS3_PROTOCOL_H_

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace verbs3 {

// How payloads move. The requests themselves always use TCP.
enum class Transport { kTcp, kRdma };
// Returns the name for the user.
const char* NameOf(Transport transport);

// The most bytes that a token can describe. Its size field has 32 bits, so 4
// GiB don't fit. This is less than what does, because parts consist of whole
// blocks of the disk. All that are common have at most 64 KiB.
inline constexpr uint64_t kMaxTokenBytes = (4ULL << 30) - (64ULL << 10);
// The key that servers use for DC targets if nobody chose another one.
inline constexpr uint32_t kDefaultDcKey = 0xffeeddcc;

// Describes a piece of the client's memory, and how a server reaches it.
struct TokenInfo {
  uint64_t address = 0;
  uint32_t size = 0;
  uint32_t rkey = 0;
  uint16_t lid = 0;
  // Only 24 bits.
  uint32_t dct_number = 0;
  std::array<uint8_t, 16> gid{};
};

// Returns the token that stands in a request.
std::string FormatToken(const TokenInfo& token);
// Returns nothing if the text isn't a token.
std::optional<TokenInfo> ParseToken(const std::string& text);
// Returns the fields of a token with their names, for the user.
std::string DescribeToken(const std::string& text);

// What the x-amz-rdma-reply header of a response says.
enum class RdmaReply {
  // There is no such header: this server knows nothing about RDMA.
  kAbsent,
  // The data went by RDMA.
  kMoved,
  // The server knows RDMA, but doesn't use it for this request.
  kDeclined,
  kFailed,
};

// Returns the meaning of this value of the header.
RdmaReply ClassifyReply(const std::string& text);

}  // namespace verbs3

#endif  // VERBS3_PROTOCOL_H_
