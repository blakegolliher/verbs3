// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "protocol.h"

#include <charconv>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "util.h"

namespace verbs3 {
namespace {

// The only version of the format, which stands in front of the GID.
constexpr int kTokenVersion = 1;

// The length of a token: its fields, and the colons between them.
constexpr size_t kTokenLength = 16 + 8 + 8 + 4 + 6 + 1 + 32 + 6;

// Appends the last `digits` hexadecimal digits of a number.
void AppendHex(std::string& text, uint64_t number, size_t digits) {
  for (size_t left = digits; left > 0; --left) {
    text += "0123456789abcdef"[(number >> (4 * (left - 1))) & 0xf];
  }
}

// Takes the fields of a token from a text, one after the other. After the first
// mistake, the results mean nothing, and AtEnd() returns false.
class TokenReader {
 public:
  // The text must outlive this.
  explicit TokenReader(std::string_view text) : text_(text) {}
  TokenReader(const TokenReader&) = delete;
  TokenReader& operator=(const TokenReader&) = delete;

  // Returns the number that the next `digits` characters are. Upper-case digits
  // are a mistake, too.
  uint64_t Number(size_t digits) {
    const std::string_view field = text_.substr(0, digits);
    uint64_t number = 0;
    const char* const end = field.data() + field.size();
    const std::from_chars_result result =
        std::from_chars(field.data(), end, number, 16);
    ok_ = ok_ && field.size() == digits && result.ec == std::errc() &&
          result.ptr == end &&
          field.find_first_of("ABCDEF") == std::string_view::npos;
    text_.remove_prefix(field.size());
    return number;
  }

  // Skips the colon behind a field.
  void Colon() {
    ok_ = ok_ && text_.starts_with(':');
    text_.remove_prefix(text_.empty() ? 0 : 1);
  }

  // Returns true if everything so far was right and nothing is left.
  bool AtEnd() const { return ok_ && text_.empty(); }

 private:
  std::string_view text_;
  bool ok_ = true;
};

}  // namespace

const char* NameOf(Transport transport) {
  return transport == Transport::kRdma ? "RDMA" : "TCP";
}

std::string FormatToken(const TokenInfo& token) {
  std::string text;
  text.reserve(kTokenLength);
  AppendHex(text, token.address, 16);
  text += ':';
  AppendHex(text, token.size, 8);
  text += ':';
  AppendHex(text, token.rkey, 8);
  text += ':';
  AppendHex(text, token.lid, 4);
  text += ':';
  AppendHex(text, token.dct_number, 6);
  text += ':';
  AppendHex(text, kTokenVersion, 1);
  text += ':';
  for (const uint8_t byte : token.gid) {
    AppendHex(text, byte, 2);
  }
  return text;
}

std::optional<TokenInfo> ParseToken(const std::string& text) {
  TokenReader reader(text);
  TokenInfo token;
  token.address = reader.Number(16);
  reader.Colon();
  token.size = static_cast<uint32_t>(reader.Number(8));
  reader.Colon();
  token.rkey = static_cast<uint32_t>(reader.Number(8));
  reader.Colon();
  token.lid = static_cast<uint16_t>(reader.Number(4));
  reader.Colon();
  token.dct_number = static_cast<uint32_t>(reader.Number(6));
  reader.Colon();
  const bool known_version = reader.Number(1) == kTokenVersion;
  reader.Colon();
  for (uint8_t& byte : token.gid) {
    byte = static_cast<uint8_t>(reader.Number(2));
  }
  if (!known_version || !reader.AtEnd()) {
    return std::nullopt;
  }
  return token;
}

std::string DescribeToken(const std::string& text) {
  const std::optional<TokenInfo> token = ParseToken(text);
  if (!token) {
    return "token (not in the documented format): " + text;
  }
  std::string gid;
  for (const uint8_t byte : token->gid) {
    AppendHex(gid, byte, 2);
  }
  return StrFormat("token: address 0x%" PRIx64 ", length %" PRIu32
                   ", rkey 0x%" PRIx32 ", LID %" PRIu16
                   ", DCT number 0x%" PRIx32 ", GID %s",
                   token->address, token->size, token->rkey, token->lid,
                   token->dct_number, gid.c_str());
}

RdmaReply ClassifyReply(const std::string& text) {
  if (text.empty()) {
    return RdmaReply::kAbsent;
  }
  if (text == "200" || text == "204" || text == "206") {
    return RdmaReply::kMoved;
  }
  return text == "501" ? RdmaReply::kDeclined : RdmaReply::kFailed;
}

}  // namespace verbs3
