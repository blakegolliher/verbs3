// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_message.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

#include "protocol.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

// Returns true for what could change how a terminal shows the rest.
bool IsControlCharacter(char character) {
  const auto code = static_cast<unsigned char>(character);
  return code < 0x20 || code == 0x7f;
}

}  // namespace

bool UsesRdma(const S3Request& request) {
  return std::holds_alternative<RdmaTransfer>(request.payload);
}

std::string ServerError::Text() const {
  const std::string name = code.empty() ? "an error without a code" : code;
  return message.empty() ? name : name + ": " + message;
}

std::optional<ServerError> ParseServerError(const std::string& body) {
  const std::optional<XmlElement> root = ParseXml(body);
  if (!root || root->name != "Error") {
    return std::nullopt;
  }
  return ServerError{root->TrimmedChildText("Code"),
                     root->TrimmedChildText("Message")};
}

std::string S3Response::Header(const std::string& name) const {
  const auto found = headers.find(ToLower(name));
  return found == headers.end() ? "" : found->second;
}

std::string S3Response::ErrorText() const {
  if (HttpSucceeded()) {
    return "";
  }
  std::string text;
  if (status == 0 || IsSuccessStatus(status)) {
    text = "server " + server_ip + ": " +
           FirstNonEmpty({curl_error, curl == CURLE_OK
                                          ? "no response"
                                          : curl_easy_strerror(curl)});
  } else {
    text = "HTTP " + std::to_string(status);
    if (const std::optional<ServerError> stated = ParseServerError(body)) {
      text += ", " + stated->Text();
    } else if (status == kHttpForbidden) {
      // The response to a HEAD has no body that explains it.
      text += ": wrong credentials or no permission";
    } else if (status == kHttpNotFound) {
      text += ": not found";
    }
    // Only downloads in several parts ask for a certain version.
    if (status == kHttpPreconditionFailed) {
      text += std::string(" (") + kObjectChanged + ")";
    }
  }
  std::replace_if(text.begin(), text.end(), IsControlCharacter, ' ');
  return text;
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
  if (!response.HttpSucceeded() &&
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
  if (!response.HttpSucceeded()) {
    return response.ErrorText();
  }
  const auto* const http = std::get_if<HttpDownload>(&request.payload);
  if (http != nullptr && response.downloaded != http->size) {
    return StrFormat("got %zu bytes instead of %zu", response.downloaded,
                     http->size);
  }
  return "";
}

}  // namespace verbs3
