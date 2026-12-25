// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What counts as a number in the answers of a server.
#include "util.h"

#include <cstdint>
#include <string_view>

#include "support/testing.h"

namespace verbs3 {
namespace {

TEST(NumbersAreDecimalDigitsAndNothingElse) {
  EXPECT(ParseUint64("0") == 0U);
  EXPECT(ParseUint64("0042") == 42U);
  EXPECT(ParseUint64("18446744073709551615") == UINT64_MAX);
  for (const char* text :
       {"", " ", "-1", "-0", "+1", " 1", "1 ", "1\n", "4x", "x4", "0x10", "1e3",
        "1.0", "1,2", "18446744073709551616", "99999999999999999999999"}) {
    EXPECT(!ParseUint64(text));
  }
  EXPECT(!ParseUint64(std::string_view("4\0", 2)));
}

}  // namespace
}  // namespace verbs3
