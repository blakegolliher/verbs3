// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "util.h"

#include "support/testing.h"

namespace verbs3 {
namespace {

// W02.02
TEST(ByteCountsAreDecimalDigitsAndNothingElse) {
  EXPECT(parseByteCount("0") == 0u);
  EXPECT(parseByteCount("0042") == 42u);
  EXPECT(parseByteCount("18446744073709551615") == UINT64_MAX);
  for (const char* text :
       {"", " ", "-1", "-0", "+1", " 1", "1 ", "1\n", "4x", "x4", "0x10", "1e3",
        "1.0", "1,2", "18446744073709551616", "99999999999999999999999"}) {
    EXPECT(!parseByteCount(text));
  }
  EXPECT(!parseByteCount(std::string_view("4\0", 2)));
}

}  // namespace
}  // namespace verbs3
