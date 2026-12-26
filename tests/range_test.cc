// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Whether the answer to a download is about the bytes that it asked for.
#include "range.h"

#include <cstdint>
#include <string>

#include "protocol.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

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

// Returns a response with these headers, of which empty ones are missing.
S3Response Response(int status, const std::string& interval,
                    const std::string& etag) {
  S3Response response;
  response.status = status;
  if (!interval.empty()) {
    response.headers["content-range"] = interval;
  }
  if (!etag.empty()) {
    response.headers["etag"] = etag;
  }
  return response;
}

// Returns a part of an object with 20 bytes.
ObjectRange WantedRange() {
  return {.first = 5, .size = 5, .object_size = 20, .etag = "\"a\""};
}

TEST(RangesOverHttpNeedStatus206) {
  EXPECT_EQ(RangeProblem(WantedRange(), Response(206, "bytes 5-9/20", "\"a\""),
                         Transport::kTcp),
            "");
  const std::string problem = RangeProblem(
      WantedRange(), Response(200, "bytes 5-9/20", "\"a\""), Transport::kTcp);
  EXPECT_CONTAINS(problem, "HTTP 200");
}

// Everything but the status must be the same as over HTTP.
TEST(RangesOverRdmaNeedTheSameEvidence) {
  for (const int status : {200, 206}) {
    EXPECT_EQ(
        RangeProblem(WantedRange(), Response(status, "bytes 5-9/20", "\"a\""),
                     Transport::kRdma),
        "");
  }
  struct Case {
    const char* interval;
    const char* etag;
  };
  // How the range arrived.
  struct Way {
    int status;
    Transport transport;
  };
  for (const auto& [interval, etag] :
       {Case{"", "\"a\""}, Case{"bytes 0-4/20", "\"a\""},
        Case{"bytes 5-10/20", "\"a\""}, Case{"bytes 5-9/21", "\"a\""},
        Case{"bytes 5-9/20", ""}, Case{"bytes 5-9/20", "\"b\""}}) {
    for (const auto& [status, transport] :
         {Way{200, Transport::kRdma}, Way{206, Transport::kRdma},
          Way{206, Transport::kTcp}}) {
      EXPECT(!RangeProblem(WantedRange(), Response(status, interval, etag),
                           transport)
                  .empty());
    }
  }
}

// A part of another object can have the same number of bytes.
TEST(WholeObjectsOverHttpNeedStatus200AndNoRange) {
  for (const uint64_t size : {uint64_t{0}, uint64_t{4}}) {
    const ObjectInfo object = {.size = size, .etag = "\"a\""};
    for (const char* etag : {"\"a\"", ""}) {
      EXPECT_EQ(WholeDownloadProblem(object, Response(200, "", etag),
                                     Transport::kTcp),
                "");
    }
    for (const int status : {201, 203, 204, 206}) {
      EXPECT(!WholeDownloadProblem(object, Response(status, "", "\"a\""),
                                   Transport::kTcp)
                  .empty());
    }
    for (const char* interval :
         {"bytes 4-7/8", "bytes 0-3/4", "bytes */0", "x"}) {
      EXPECT(!WholeDownloadProblem(object, Response(200, interval, "\"a\""),
                                   Transport::kTcp)
                  .empty());
    }
    EXPECT(!WholeDownloadProblem(object, Response(200, "", "\"b\""),
                                 Transport::kTcp)
                .empty());
  }
}

// With RDMA, the status describes the empty HTTP body. But what the server says
// about the range must not contradict the request.
TEST(WholeObjectsOverRdmaMustNotBeParts) {
  const ObjectInfo object = {.size = 4, .etag = "\"a\""};
  for (const int status : {200, 204, 206}) {
    for (const char* interval : {"", "bytes 0-3/4"}) {
      EXPECT_EQ(
          WholeDownloadProblem(object, Response(status, interval, "\"a\""),
                               Transport::kRdma),
          "");
    }
    for (const char* interval :
         {"bytes 4-7/8", "bytes 0-3/8", "bytes 0-2/4", "bytes */4", "x"}) {
      EXPECT(!WholeDownloadProblem(object, Response(status, interval, "\"a\""),
                                   Transport::kRdma)
                  .empty());
    }
    EXPECT(!WholeDownloadProblem(object, Response(status, "", "\"b\""),
                                 Transport::kRdma)
                .empty());
  }
}

// "*" matches every version, a weak tag never matches, and everything else
// that isn't exactly one tag means whatever the server makes of it.
TEST(OnlyOneStrongEtagIdentifiesAVersion) {
  for (const char* etag : {"\"a\"", "\"0123abcd-2\"", "\"a,b\"", "\"*\"",
                           "\"W/\"", "\"!#~\"", "\"\xc3\xbc\""}) {
    EXPECT(IdentifiesVersion(etag));
  }
  for (const char* etag :
       {"", "*", "a", "\"", "\"\"", "\"a", "a\"", "W/\"a\"", "w/\"a\"",
        "\"a\", \"b\"", "\"a\",\"b\"", "\"a\"\"b\"", "\"a\", *", "\"a b\"",
        "\"a\tb\"", "\"a\x7f\"", "\"a\" ", " \"a\""}) {
    EXPECT(!IdentifiesVersion(etag));
  }
}

}  // namespace
}  // namespace verbs3
