// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The RDMA token and the server's reply to it.
#include "protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "nic.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

// Returns a token for a common NIC.
TokenInfo MakeToken() {
  TokenInfo token;
  token.address = 0x7f8cd8e00000;
  token.size = 0x100000;
  token.rkey = 0xabc;
  token.dct_number = 0x9;
  token.gid = GidOf("192.0.2.5");
  return token;
}

// Every field and every byte has a different value, so that nothing can be
// swapped unnoticed.
TEST(TokenHasAllFieldsInOrder) {
  TokenInfo token;
  token.address = 0x1a2b3c4d5e6f7081;
  token.size = 0x92a3b4c5;
  token.rkey = 0xd6f80919;
  token.lid = 0x2a3c;
  token.dct_number = 0x4b5d6e;
  token.gid = {0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
               0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef};
  EXPECT_EQ(FormatToken(token),
            "1a2b3c4d5e6f7081:92a3b4c5:d6f80919:2a3c:4b5d6e:1:"
            "e0e1e2e3e4e5e6e7e8e9eaebecedeeef");
}

TEST(TokenKeepsLeadingZeros) {
  EXPECT_EQ(FormatToken(MakeToken()),
            "00007f8cd8e00000:00100000:00000abc:0000:000009:1:"
            "00000000000000000000ffffc0000205");
}

TEST(NoFieldOfATokenCanGrow) {
  TokenInfo token;
  token.address = UINT64_MAX;
  token.size = static_cast<uint32_t>(kMaxTokenBytes);
  token.rkey = UINT32_MAX;
  token.lid = UINT16_MAX;
  token.dct_number = 0xffffff;
  token.gid.fill(0xff);
  EXPECT_EQ(FormatToken(token),
            "ffffffffffffffff:ffff0000:ffffffff:ffff:ffffff:1:"
            "ffffffffffffffffffffffffffffffff");
}

TEST(TokensCanBeRead) {
  TokenInfo token = MakeToken();
  token.lid = 7;
  const TokenInfo read = ParseToken(FormatToken(token)).value();
  EXPECT_EQ(read.address, token.address);
  EXPECT_EQ(read.size, token.size);
  EXPECT_EQ(read.rkey, token.rkey);
  EXPECT_EQ(read.lid, token.lid);
  EXPECT_EQ(read.dct_number, token.dct_number);
  EXPECT(read.gid == token.gid);
}

TEST(OtherTextIsNoToken) {
  const std::string good = FormatToken(MakeToken());
  EXPECT(ParseToken(good).has_value());
  EXPECT(!ParseToken(""));
  EXPECT(!ParseToken("hello"));
  EXPECT(!ParseToken(good.substr(1)));
  EXPECT(!ParseToken(good.substr(0, good.size() - 1)));
  EXPECT(!ParseToken(good + "0"));
  EXPECT(!ParseToken(" " + good));
  std::string upper_case = good;
  upper_case[4] = 'F';  // It was 'f'.
  EXPECT(!ParseToken(upper_case));
  std::string other_version = good;
  other_version[good.rfind(':') - 1] = '2';
  EXPECT(!ParseToken(other_version));
  for (size_t i = 0; i < good.size(); ++i) {
    std::string wrong = good;
    wrong[i] = 'x';
    EXPECT(!ParseToken(wrong));
  }
}

TEST(DescriptionsNameEveryField) {
  EXPECT_EQ(DescribeToken(FormatToken(MakeToken())),
            "token: address 0x7f8cd8e00000, length 1048576, rkey 0xabc, LID 0, "
            "DCT number 0x9, GID 00000000000000000000ffffc0000205");
  EXPECT_EQ(DescribeToken("hello"),
            "token (not in the documented format): hello");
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
