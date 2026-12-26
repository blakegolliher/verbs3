// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "response_parser.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <variant>

#include "s3_message.h"
#include "util.h"

namespace verbs3 {
namespace {

// Returns the number in a line like "HTTP/1.1 200 OK", or 0 if there is none.
int ParseStatusLine(const std::string& line) {
  constexpr size_t kDigits = 3;
  const size_t space = line.find(' ');
  if (space == std::string::npos) {
    return 0;
  }
  return ParseInt(line.substr(space + 1, kDigits), 100, 999).value_or(0);
}

}  // namespace

void AddHeadLine(const std::string& line, bool keeps_head,
                 S3Response& response) {
  const size_t colon = line.find(':');
  if (line.starts_with("HTTP/")) {
    // This is a new response. The one before was a 100 Continue.
    response.status = ParseStatusLine(line);
    response.headers.clear();
    response.response_head.clear();
  } else if (colon != std::string::npos) {
    const std::string value = Trim(line.substr(colon + 1));
    const auto [header, added] =
        response.headers.emplace(ToLower(Trim(line.substr(0, colon))), value);
    if (!added) {  // It means the same as a list, see RFC 9110, section 5.3.
      header->second += ", " + value;
    }
  }
  if (keeps_head) {
    response.response_head += line;
  }
}

bool AddBodyPiece(const S3Request& request, const char* data, size_t size,
                  S3Response& response) {
  std::string& body = response.body;
  const size_t space = request.max_body - body.size();
  const bool is_success = IsSuccessStatus(response.status);
  if (is_success && UsesRdma(request) && size > space) {
    response.curl_error =
        "the server sent the object over HTTP instead of RDMA";
    return false;
  }
  const auto* const download = std::get_if<HttpDownload>(&request.payload);
  if (!is_success || download == nullptr) {  // Then the body is a message.
    body.append(data, std::min(size, space));
    return true;
  }
  if (size > download->size - response.downloaded) {
    response.curl_error = StrFormat(
        "the server sent more than the expected %zu bytes", download->size);
    return false;
  }
  std::memcpy(static_cast<char*>(download->data) + response.downloaded, data,
              size);
  response.downloaded += size;
  return true;
}

std::string WithoutSecrets(const std::string& head) {
  std::string output;
  size_t start = 0;
  while (start < head.size()) {
    // Without a line end, the rest is the last line.
    const size_t end = std::min(head.find('\n', start), head.size() - 1) + 1;
    std::string line = head.substr(start, end - start);
    for (const char* secret : {"authorization:", "x-amz-security-token:"}) {
      if (ToLower(line).starts_with(secret)) {
        line = std::string(secret) + " [removed]\r\n";
      }
    }
    output += line;
    start = end;
  }
  return output;
}

}  // namespace verbs3
