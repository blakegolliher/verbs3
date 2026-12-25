// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What the user gets to see of single requests.
#include "request_log.h"

#include <string>

#include "protocol.h"
#include "s3_message.h"
#include "source.h"
#include "support/testing.h"
#include "util.h"

namespace verbs3 {
namespace {

Task MakeDownload() {
  Task task;
  task.request.method = "GET";
  task.request.bucket = "bucket";
  task.request.key = "some/key";
  task.direction = Direction::kDownload;
  task.offset = 2 * kMib;
  task.size = kMib;
  task.part = 2;
  return task;
}

S3Response MakeResponse() {
  S3Response response;
  response.status = 206;
  response.server_ip = "10.0.0.1";
  response.seconds = 0.0025;
  response.request_head = "GET /bucket/some/key HTTP/1.1\r\n\r\n";
  response.response_head = "HTTP/1.1 206 Partial Content\r\n\r\n";
  return response;
}

// Returns what LogRequest() prints.
std::string LogOf(const Task& task, const S3Response& response,
                  bool with_headers) {
  return testing::OutputOf([&] { LogRequest(task, response, with_headers); });
}

constexpr char kSummary[] =
    "GET some/key part 3: HTTP 206 from 10.0.0.1, 1.0 MiB in 2.50 ms";

TEST(ErrorsNameTheRequest) {
  Task task = MakeDownload();
  EXPECT_EQ(Describe(task),
            "GET s3://bucket/some/key (offset 2097152, 1048576 bytes)");
  task.size = 0;
  EXPECT_EQ(Describe(task), "GET s3://bucket/some/key");
}

TEST(HeadersAreOnlyThereIfAskedFor) {
  const Task task = MakeDownload();
  const S3Response response = MakeResponse();
  EXPECT_EQ(LogOf(task, response, /*with_headers=*/false),
            std::string(kSummary) + "\n");
  EXPECT_EQ(LogOf(task, response, /*with_headers=*/true),
            std::string(kSummary) + "\n" + response.request_head +
                response.response_head + "\n");
}

TEST(RdmaRequestsShowTokenAndReply) {
  TokenInfo info;
  info.address = 0x7000;
  info.size = kMib;
  info.rkey = 0x1234;
  const std::string token = FormatToken(info);
  Task task = MakeDownload();
  task.request.payload = RdmaTransfer{token, kMib};
  S3Response response = MakeResponse();
  response.headers = {{"x-amz-rdma-reply", "200"}};
  const std::string of_token =
      "\n    " + DescribeToken(token) + "; server verb (inferred): RDMA ";
  EXPECT_EQ(
      LogOf(task, response, /*with_headers=*/false),
      std::string(kSummary) + ", x-amz-rdma-reply=200" + of_token + "WRITE\n");

  response.headers["x-amz-rdma-bytes-transferred"] = "1048576";
  task.direction = Direction::kUpload;
  EXPECT_EQ(LogOf(task, response, /*with_headers=*/false),
            std::string(kSummary) +
                ", x-amz-rdma-reply=200, x-amz-rdma-bytes-transferred=1048576" +
                of_token + "READ\n");
}

}  // namespace
}  // namespace verbs3
