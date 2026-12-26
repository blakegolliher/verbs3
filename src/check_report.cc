// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "check_report.h"

#include <cstdio>
#include <string>

#include "protocol.h"
#include "s3_message.h"

namespace verbs3 {
namespace {

// Prints a line of the report at once, because the next step can take a while.
void PrintLine(const char* verdict, const std::string& step,
               const std::string& detail) {
  std::printf("  %-4s  %-34s %s\n", verdict, step.c_str(), detail.c_str());
  std::fflush(stdout);
}

}  // namespace

void CheckReport::AddStep(bool passed, const std::string& step,
                          const std::string& detail) {
  PrintLine(passed ? "PASS" : "FAIL", step, detail);
  if (!passed) {
    ++failed_;
  }
}

void CheckReport::AddUnconfirmed(const std::string& step,
                                 const std::string& reason) {
  PrintLine("n/a", step, reason);
  ++unconfirmed_;
}

void CheckReport::AddNote(const std::string& subject, const std::string& text) {
  PrintLine("note", subject, text);
}

void CheckReport::LogToken(const std::string& token,
                           Direction direction) const {
  if (verbosity_ == 0) {
    return;
  }
  std::printf("        %s\n", DescribeToken(token).c_str());
  std::printf(
      "        the server is expected to issue RDMA %s (inferred from the "
      "protocol)\n",
      direction == Direction::kUpload ? "READ, pulling from our buffer"
                                      : "WRITE, pushing into our buffer");
}

void CheckReport::LogResponse(const S3Request& request,
                              const S3Response& response) const {
  if (verbosity_ > 1) {
    std::printf("\n%s%s%s\n", response.request_head.c_str(),
                response.response_head.c_str(), response.body.c_str());
  } else if (verbosity_ > 0) {
    std::printf(
        "        %s %s: HTTP %d from %s in %.2f ms, x-amz-rdma-reply='%s', "
        "x-amz-rdma-bytes-transferred='%s'\n",
        request.method.c_str(), request.key.c_str(), response.status,
        response.server_ip.c_str(), response.seconds * 1000,
        response.Header(kRdmaReplyHeader).c_str(),
        response.Header(kRdmaBytesHeader).c_str());
  }
}

}  // namespace verbs3
