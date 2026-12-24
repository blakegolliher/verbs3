// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// One connection: which requests it sends, and how to read an answer.
#include "s3.h"

#include <string>

#include "support/fake_nic.h"
#include "support/fake_store.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

S3Request Request(const std::string& method, const Payload& payload) {
  S3Request request;
  request.method = method;
  request.bucket = "bucket";
  request.key = "object";
  request.payload = payload;
  return request;
}

// W19.01: libcurl would leave such a body out, or put the answer where nobody
// looks for it. So these requests must not get as far as the server.
TEST(RequestsCarryOnlyWhatTheirMethodCan) {
  FakeStore store;
  const S3Config config = store.Config();
  S3Conn connection(config, 0);
  char data[4] = {'d', 'a', 't', 'a'};
  const HttpUpload upload{data, sizeof(data)};
  const HttpDownload download{data, sizeof(data)};
  const RdmaTransfer rdma{"token", sizeof(data)};

  for (const char* method : {"GET", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.run(Request(method, upload)), "can't carry");
  }
  for (const char* method : {"PUT", "POST", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.run(Request(method, download)), "can't carry");
  }
  for (const char* method : {"POST", "HEAD", "DELETE"}) {
    EXPECT_ERROR(connection.run(Request(method, rdma)), "can't carry");
  }
  // There is nothing to move, or no way to do it.
  for (const char* method : {"GET", "PUT"}) {
    EXPECT_ERROR(connection.run(Request(method, RdmaTransfer{"token", 0})),
                 "can't carry");
    EXPECT_ERROR(connection.run(Request(method, RdmaTransfer{"", 4})),
                 "can't carry");
  }
  EXPECT_ERROR(connection.run(Request("PUT", HttpUpload{nullptr, 4})),
               "can't carry");
  EXPECT_ERROR(connection.run(Request("GET", HttpDownload{nullptr, 4})),
               "can't carry");
  EXPECT(store.log().empty());

  // The same connection still does everything that makes sense.
  EXPECT(connection.run(Request("PUT", upload)).httpSucceeded());
  EXPECT(store.objects().at("object") == "data");
  data[0] = 'x';
  EXPECT_EQ(connection.run(Request("GET", download)).downloaded, 4u);
  EXPECT(std::string(data, 4) == "data");
  EXPECT(
      connection.run(Request("PUT", HttpUpload{nullptr, 0})).httpSucceeded());
  EXPECT(store.objects().at("object").empty());
  EXPECT_EQ(connection.run(Request("GET", HttpDownload{nullptr, 0})).status,
            200);
  for (const char* method : {"HEAD", "GET", "DELETE"}) {
    EXPECT(connection.run(Request(method, NoPayload{})).httpSucceeded());
  }
}

// W19.01
TEST(HeaderNamesHaveNoCase) {
  FakeStore store;
  store.set_faults([](const StoreRequest&) {
    Fault fault;
    fault.reply = StoreReply{200, {{"X-Amz-Mixed-CASE", "Value"}}, "", {}};
    return fault;
  });
  const S3Config config = store.Config();
  S3Conn connection(config, 0);
  const S3Response response = connection.run(Request("GET", NoPayload{}));
  for (const char* name :
       {"x-amz-mixed-case", "X-AMZ-MIXED-CASE", "X-Amz-Mixed-CASE"}) {
    EXPECT_EQ(response.header(name), "Value");
  }
  EXPECT_EQ(response.header("x-amz-mixed"), "");
}

// When can a transfer by RDMA be trusted?
TEST(RdmaNeedsAConfirmation) {
  struct Case {
    const char* what;
    long status;
    const char* reply;  // empty: no such header
    const char* bytes;  // the same
    bool put;
    bool accepted;
  };
  const Case cases[] = {
      {"GET confirmed", 200, "200", "4096", false, true},
      {"GET without a byte count", 200, "200", "", false, false},
      {"GET with too few bytes", 200, "200", "4095", false, false},
      {"PUT without a byte count", 200, "200", "", true, true},
      {"PUT with too few bytes", 200, "200", "0", true, false},
      {"token ignored", 200, "", "", true, false},
      {"declined behind HTTP 200", 200, "501", "", true, false},
      {"HTTP error", 500, "200", "4096", false, false},
  };
  for (const Case& c : cases) {
    S3Response response;
    response.status = c.status;
    if (*c.reply != '\0') {
      response.headers["x-amz-rdma-reply"] = c.reply;
    }
    if (*c.bytes != '\0') {
      response.headers["x-amz-rdma-bytes-transferred"] = c.bytes;
    }
    const bool accepted = rdmaProblem(response, c.put, 4096).empty();
    EXPECT_EQ(std::string(c.what) + (accepted ? ": yes" : ": no"),
              std::string(c.what) + (c.accepted ? ": yes" : ": no"));
  }
}

}  // namespace
}  // namespace verbs3
