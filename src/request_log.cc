// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "request_log.h"

#include <cinttypes>
#include <cstdio>
#include <string>
#include <variant>

#include "protocol.h"
#include "s3_message.h"
#include "s3_url.h"
#include "source.h"
#include "util.h"

namespace verbs3 {

std::string Describe(const Task& task) {
  const S3Request& request = task.request;
  std::string text =
      request.method + " " + FormatS3Url(request.bucket, request.key);
  if (task.size > 0) {
    text +=
        StrFormat(" (offset %" PRIu64 ", %zu bytes)", task.offset, task.size);
  }
  return text;
}

void LogRequest(const Task& task, const S3Response& response,
                bool with_headers) {
  const S3Request& request = task.request;
  std::string text =
      StrFormat("%s %s part %" PRIu32 ": HTTP %d from %s, %s in %.2f ms",
                request.method.c_str(), request.key.c_str(), task.part + 1,
                response.status, response.server_ip.c_str(),
                HumanBytes(task.size).c_str(), response.seconds * 1000);
  if (const auto* const rdma = std::get_if<RdmaTransfer>(&request.payload)) {
    text += ", x-amz-rdma-reply=" + response.Header("x-amz-rdma-reply");
    const std::string moved = response.Header("x-amz-rdma-bytes-transferred");
    if (!moved.empty()) {
      text += ", x-amz-rdma-bytes-transferred=" + moved;
    }
    text += "\n    " + DescribeToken(rdma->token) +
            "; server verb (inferred): RDMA " +
            (task.transfer == Transfer::kUpload ? "READ" : "WRITE");
  }
  if (with_headers) {
    text +=
        "\n" + response.request_head + response.response_head + response.body;
  }
  std::puts(text.c_str());
}

}  // namespace verbs3
