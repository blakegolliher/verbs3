// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "protocol.h"

#include "util.h"

namespace verbs3 {

std::string FormatToken(uint64_t addr, uint32_t size, uint32_t rkey,
                        uint16_t lid, uint32_t dctn, const uint8_t gid[16]) {
  std::string token = StrFormat(
      "%016llx:%08x:%08x:%04x:%06x:1:", static_cast<unsigned long long>(addr),
      size, rkey, lid, dctn & 0xffffff);
  for (int i = 0; i < 16; i++) {
    token += StrFormat("%02x", gid[i]);
  }
  return token;
}

bool DecodeToken(const std::string& token, TokenInfo& out) {
  static const size_t kWidths[] = {16, 8, 8, 4, 6, 1, 32};
  std::string field[7];
  size_t pos = 0;
  for (int i = 0; i < 7; i++) {
    if (i > 0 && (pos >= token.size() || token[pos++] != ':')) {
      return false;
    }
    field[i] = token.substr(pos, kWidths[i]);
    if (field[i].size() != kWidths[i] ||
        field[i].find_first_not_of("0123456789abcdef") != std::string::npos) {
      return false;
    }
    pos += kWidths[i];
  }
  if (pos != token.size() || field[5] != "1") {
    return false;
  }

  const auto number = [&](int i) { return std::stoull(field[i], nullptr, 16); };
  out = {number(0),
         static_cast<uint32_t>(number(1)),
         static_cast<uint32_t>(number(2)),
         static_cast<uint16_t>(number(3)),
         static_cast<uint32_t>(number(4)),
         field[6]};
  return true;
}

const char* NameOf(Transport transport) {
  return transport == Transport::kRdma ? "RDMA" : "TCP";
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
