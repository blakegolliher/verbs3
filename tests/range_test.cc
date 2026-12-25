// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "range.h"

#include "support/testing.h"

namespace verbs3 {
namespace {

// W03.03
TEST(ContentRangesMustBeCompleteAndPossible) {
  EXPECT(ParseContentRange("bytes 0-0/1") == (ContentRange{0, 0, 1}));
  EXPECT(ParseContentRange("bytes 5-9/10") == (ContentRange{5, 9, 10}));
  EXPECT(
      ParseContentRange("bytes 0-18446744073709551614/18446744073709551615") ==
      (ContentRange{0, UINT64_MAX - 1, UINT64_MAX}));
  for (const char* text :
       {"",
        "bytes",
        "bytes ",
        "bytes 5-9",
        "bytes 5-9/",
        "bytes 5-9/*",
        "bytes */10",
        "bytes -9/10",
        "bytes 5-/10",
        "bytes 9-5/10",
        "bytes 5-10/10",
        "bytes  5-9/10",
        "bytes 5 - 9/10",
        "bytes 5-9/10 ",
        "bytes 5-9/10x",
        "bytes +5-9/10",
        "bytes=5-9/10",
        "items 5-9/10",
        "5-9/10",
        "bytes 5/9-10",
        "bytes 5-9-9/10",
        "bytes 5-9/10/10",
        "bytes 0-18446744073709551616/18446744073709551617"}) {
    EXPECT(!ParseContentRange(text));
  }
}

class RangeReply {
 public:
  RangeReply(long status, const std::string& interval,
             const std::string& etag) {
    response_.status = status;
    if (!interval.empty()) {
      response_.headers["content-range"] = interval;
    }
    if (!etag.empty()) {
      response_.headers["etag"] = etag;
    }
  }
  std::string Problem(bool rdma) const {
    return RangeProblem({5, 5, 20, "\"a\""}, response_, rdma);
  }

 private:
  S3Response response_;
};

TEST(RangesOverHttpNeedStatus206) {
  EXPECT_EQ(RangeReply(206, "bytes 5-9/20", "\"a\"").Problem(false), "");
  const std::string problem =
      RangeReply(200, "bytes 5-9/20", "\"a\"").Problem(false);
  EXPECT(problem.find("HTTP 200") != std::string::npos);
}

// Everything but the status must be the same as over HTTP. W03.04 has to show
// what real servers send.
TEST(RangesOverRdmaNeedTheSameEvidence) {
  EXPECT_EQ(RangeReply(200, "bytes 5-9/20", "\"a\"").Problem(true), "");
  EXPECT_EQ(RangeReply(206, "bytes 5-9/20", "\"a\"").Problem(true), "");
  struct Case {
    const char* interval;
    const char* etag;
  };
  for (const auto& [interval, etag] :
       {Case{"", "\"a\""}, Case{"bytes 0-4/20", "\"a\""},
        Case{"bytes 5-10/20", "\"a\""}, Case{"bytes 5-9/21", "\"a\""},
        Case{"bytes 5-9/20", ""}, Case{"bytes 5-9/20", "\"b\""}}) {
    EXPECT(!RangeReply(200, interval, etag).Problem(true).empty());
    EXPECT(!RangeReply(206, interval, etag).Problem(true).empty());
    EXPECT(!RangeReply(206, interval, etag).Problem(false).empty());
  }
}

TEST(OnlyStrongEtagsIdentifyAVersion) {
  EXPECT(IdentifiesVersion("\"a\""));
  EXPECT(!IdentifiesVersion(""));
  EXPECT(!IdentifiesVersion("W/\"a\""));
}

}  // namespace
}  // namespace verbs3
