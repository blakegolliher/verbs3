// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA token and the server's reply to it.
#include "protocol.h"

#include <cstring>
#include <string>

#include "support/testing.h"

namespace verbs3 {
namespace {

// An IPv4-mapped GID, as with RoCE: 192.0.2.5
constexpr uint8_t kRoceGid[16] = {0, 0, 0,    0,    0,   0, 0, 0,
                                  0, 0, 0xff, 0xff, 192, 0, 2, 5};

// Every field and every byte has a different value, so that nothing can be
// swapped unnoticed.
TEST(TokenHasAllFieldsInOrder) {
  const uint8_t gid[16] = {0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
                           0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef};
  EXPECT_EQ(FormatToken(0x1a2b3c4d5e6f7081, 0x92a3b4c5, 0xd6f80919, 0x2a3c,
                        0x4b5d6e, gid),
            "1a2b3c4d5e6f7081:92a3b4c5:d6f80919:2a3c:4b5d6e:1:"
            "e0e1e2e3e4e5e6e7e8e9eaebecedeeef");
}

TEST(TokenKeepsLeadingZeros) {
  EXPECT_EQ(FormatToken(0x7f8cd8e00000, 0x100000, 0xabc, 0, 0x9, kRoceGid),
            "00007f8cd8e00000:00100000:00000abc:0000:000009:1:"
            "00000000000000000000ffffc0000205");
}

TEST(NoFieldOfATokenCanGrow) {
  uint8_t gid[16];
  std::memset(gid, 0xff, sizeof(gid));
  EXPECT_EQ(FormatToken(UINT64_MAX, static_cast<uint32_t>(kMaxTokenBytes),
                        UINT32_MAX, UINT16_MAX, 0xffffff, gid),
            "ffffffffffffffff:ffff0000:ffffffff:ffff:ffffff:1:"
            "ffffffffffffffffffffffffffffffff");
}

TEST(TokensCanBeDecoded) {
  TokenInfo token;
  EXPECT(DecodeToken(
      FormatToken(0x7f8cd8e00000, 0x100000, 0xabc, 7, 0x9, kRoceGid), token));
  EXPECT_EQ(token.addr, 0x7f8cd8e00000u);
  EXPECT_EQ(token.size, 0x100000u);
  EXPECT_EQ(token.rkey, 0xabcu);
  EXPECT_EQ(token.lid, 7u);
  EXPECT_EQ(token.dctn, 9u);
  EXPECT_EQ(token.gid, "00000000000000000000ffffc0000205");

  const std::string short_field =
      "7f8cd8e00000:00100000:00000abc:0000:000009:1:";
  for (const std::string& text :
       {std::string("hello"), short_field + std::string(32, '0')}) {
    EXPECT(!DecodeToken(text, token));
    EXPECT_EQ(token.dctn, 9u);  // still the one from above
  }
}

TEST(RepliesHaveFourMeanings) {
  EXPECT(ClassifyReply("") == RdmaReply::kAbsent);
  for (const char* text : {"200", "204", "206"}) {
    EXPECT(ClassifyReply(text) == RdmaReply::kMoved);
  }
  EXPECT(ClassifyReply("501") == RdmaReply::kDeclined);
  for (const char* text : {"200xyz", "500", "0", "x"}) {
    EXPECT(ClassifyReply(text) == RdmaReply::kFailed);
  }
}

}  // namespace
}  // namespace verbs3
