// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "answer.h"

#include <curl/curl.h>

#include <optional>
#include <string>

#include "protocol.h"
#include "s3_message.h"

namespace verbs3 {

bool IsTransient(const std::string& error_code) {
  return error_code == "InternalError" || error_code == "RequestTimeout" ||
         error_code == "ServiceUnavailable" || error_code == "SlowDown";
}

Answer Classify(const S3Response& response) {
  if (response.HttpSucceeded()) {
    return Answer::kSuccess;
  }
  if (!response.sent) {
    // If there is no connection from this address, that won't change.
    return response.curl == CURLE_INTERFACE_FAILED ? Answer::kPermanentError
                                                   : Answer::kTransientError;
  }
  const int status = response.status;
  // 502 and 504 come from a gateway that got no answer from the server behind
  // it.
  if (response.curl != CURLE_OK || status == 0 || status == kHttpBadGateway ||
      status == kHttpGatewayTimeout) {
    return Answer::kUnclear;
  }
  if (status == kHttpRequestTimeout || status == kHttpTooManyRequests ||
      status == kHttpInternalServerError || status == kHttpServiceUnavailable) {
    return Answer::kTransientError;
  }
  const std::optional<ServerError> stated = ParseServerError(response.body);
  return stated && IsTransient(stated->code) ? Answer::kTransientError
                                             : Answer::kPermanentError;
}

bool IsRetryable(const S3Response& response, bool used_rdma) {
  switch (response.curl) {
    case CURLE_INTERFACE_FAILED:
    case CURLE_ABORTED_BY_CALLBACK:  // It was cancelled.
    case CURLE_WRITE_ERROR:          // The body is none that we asked for.
      return false;
    default:
      break;
  }
  const RdmaReply reply = ClassifyReply(response.Header(kRdmaReplyHeader));
  const bool knows_no_rdma =
      reply == RdmaReply::kAbsent && IsSuccessStatus(response.status);
  if (used_rdma && (reply == RdmaReply::kDeclined || knows_no_rdma)) {
    return false;
  }
  // After a success the payload was incomplete, so that is worth it, too.
  return Classify(response) != Answer::kPermanentError;
}

}  // namespace verbs3
