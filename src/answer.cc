// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "answer.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

#include "protocol.h"
#include "s3_message.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns the reason why this success isn't the one that the request needs.
std::string WrongStatus(const S3Response& response, int needed) {
  return StrFormat("HTTP %d instead of %d", response.status, needed);
}

// Returns true if this request is about one version of an object.
bool NamesVersion(const S3Request& request) {
  return std::any_of(
      request.query.begin(), request.query.end(),
      [](const NamedText& parameter) { return parameter.name == "versionId"; });
}

// Returns true if the server says that it keeps the data of an object that it
// deleted.
bool KeepsVersion(const S3Response& response) {
  return response.Header("x-amz-delete-marker") == "true" ||
         !CreatedVersion(response).empty();
}

}  // namespace

// ---- For every request ------------------------------------------------------

bool IsTransient(const std::string& error_code) {
  return error_code == "InternalError" || error_code == "RequestTimeout" ||
         error_code == "ServiceUnavailable" || error_code == "SlowDown";
}

Answer Classify(const S3Response& response) {
  if (response.status == kHttpAccepted) {
    return Answer::kUnclear;
  }
  if (response.HasSuccessStatus()) {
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

std::string AnswerProblem(const S3Response& response) {
  if (response.HasSuccessStatus() && response.status == kHttpAccepted) {
    return "the server only accepted the request, and doesn't say that it is "
           "done (HTTP 202)";
  }
  return response.ErrorText();
}

// ---- Is it done? ------------------------------------------------------------

std::string StoreProblem(const S3Response& response) {
  if (Classify(response) != Answer::kSuccess) {
    return AnswerProblem(response);
  }
  // S3 sends 200. The others mean the same in HTTP, see RFC 9110, section
  // 9.3.4.
  const int status = response.status;
  const bool is_stored =
      status == kHttpOk || status == kHttpCreated || status == kHttpNoContent;
  return is_stored ? "" : WrongStatus(response, kHttpOk);
}

std::string WholeObjectProblem(const S3Response& response) {
  if (!response.HasSuccessStatus()) {
    return response.ErrorText();
  }
  constexpr char kNotWhole[] = "the answer is not for the whole object: ";
  if (response.status != kHttpOk) {
    return kNotWhole + WrongStatus(response, kHttpOk);
  }
  const std::string range = response.Header("content-range");
  return range.empty() ? ""
                       : kNotWhole + ("it names the range '" + range + "'");
}

std::string DeletionProblem(const S3Request& request,
                            const S3Response& response) {
  if (response.status == kHttpNotFound) {
    return "";  // It is gone already.
  }
  if (Classify(response) != Answer::kSuccess) {
    return AnswerProblem(response);
  }
  if (response.status != kHttpOk && response.status != kHttpNoContent) {
    return WrongStatus(response, kHttpNoContent);
  }
  if (!NamesVersion(request) && KeepsVersion(response)) {
    return "the bucket keeps old versions of its objects, so the data can "
           "still be there";
  }
  return "";
}

std::string RdmaProblem(const S3Response& response, Direction direction,
                        uint64_t size) {
  const bool is_upload = direction == Direction::kUpload;
  const bool is_2xx = IsSuccessStatus(response.status);
  const std::string reply = response.Header(kRdmaReplyHeader);
  const RdmaReply meaning = ClassifyReply(reply);
  if (meaning == RdmaReply::kDeclined) {
    return "the server declined RDMA" +
           (is_2xx ? "" : " (" + response.ErrorText() + ")");
  }
  // S3Connection ends the transfer if the object comes over HTTP. The cause is
  // the ignored token then, not the transport.
  const bool object_in_body = is_2xx && response.curl == CURLE_WRITE_ERROR;
  if (!response.HasSuccessStatus() &&
      !(object_in_body && meaning == RdmaReply::kAbsent)) {
    return response.ErrorText();
  }
  if (meaning == RdmaReply::kAbsent) {
    return std::string(
               "the server doesn't support RDMA, it ignored the RDMA token") +
           (is_upload ? ". It probably stored an empty object" : "");
  }
  if (meaning == RdmaReply::kFailed) {
    return "the RDMA transfer failed, the server's reply is '" + reply + "'";
  }
  if (Classify(response) != Answer::kSuccess) {  // It is only a promise.
    return AnswerProblem(response);
  }

  const auto moved = response.headers.find(kRdmaBytesHeader);
  if (moved == response.headers.end()) {
    return is_upload ? ""
                     : "the server didn't say how many bytes it moved by RDMA";
  }
  if (moved->second != std::to_string(size)) {
    return "the server moved '" + moved->second +
           "' bytes by RDMA instead of " + std::to_string(size);
  }
  return "";
}

std::string PayloadProblem(const S3Request& request,
                           const S3Response& response) {
  if (const auto* const rdma = std::get_if<RdmaTransfer>(&request.payload)) {
    return RdmaProblem(
        response,
        request.method == "PUT" ? Direction::kUpload : Direction::kDownload,
        rdma->size);
  }
  if (std::holds_alternative<HttpUpload>(request.payload)) {
    return StoreProblem(response);
  }
  if (!response.HasSuccessStatus()) {
    return response.ErrorText();
  }
  const auto* const http = std::get_if<HttpDownload>(&request.payload);
  if (http != nullptr && response.downloaded != http->size) {
    return StrFormat("got %zu bytes instead of %zu", response.downloaded,
                     http->size);
  }
  return "";
}

// ---- What else it says ------------------------------------------------------

std::string CreatedVersion(const S3Response& response) {
  return IsSuccessStatus(response.status) ? response.Header("x-amz-version-id")
                                          : "";
}

// ---- Another attempt? -------------------------------------------------------

bool IsRetryable(const S3Request& request, const S3Response& response) {
  switch (response.curl) {
    case CURLE_INTERFACE_FAILED:
    case CURLE_ABORTED_BY_CALLBACK:  // It was cancelled.
    case CURLE_WRITE_ERROR:          // The body is none that we asked for.
      return false;
    default:
      break;
  }
  if (response.status == kHttpAccepted) {
    return false;  // The server may still be at work on this attempt.
  }
  const bool is_success = IsSuccessStatus(response.status);
  if (UsesRdma(request)) {
    const RdmaReply reply = ClassifyReply(response.Header(kRdmaReplyHeader));
    const bool knows_no_rdma = reply == RdmaReply::kAbsent && is_success;
    if (reply == RdmaReply::kDeclined || knows_no_rdma) {
      return false;
    }
  } else if (request.method == "PUT" && response.HasSuccessStatus()) {
    return false;  // The server has all of the data, but doesn't say more.
  }
  // After a success the payload was incomplete, so that is worth it, too.
  return Classify(response) != Answer::kPermanentError;
}

bool CanAskAgain(Answer answer, const S3Response& response) {
  if (IsSuccessStatus(response.status) && response.status != kHttpOk) {
    // The server understood the request, and may still be at work on it.
    return false;
  }
  return answer == Answer::kUnclear || answer == Answer::kTransientError;
}

}  // namespace verbs3
