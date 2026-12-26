// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_message.h"

#include <curl/curl.h>

#include <algorithm>
#include <optional>
#include <string>
#include <variant>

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

bool HasBody(const S3Request& request) {
  return request.method == "PUT" || request.method == "POST";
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
  if (HasSuccessStatus()) {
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

}  // namespace verbs3
