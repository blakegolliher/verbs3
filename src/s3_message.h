// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Requests to an S3 server and its responses.
#ifndef VERBS3_S3_MESSAGE_H_
#define VERBS3_S3_MESSAGE_H_

#include <curl/curl.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

#include "util.h"

namespace verbs3 {

// Why a download stopped, for the user.
inline constexpr char kObjectChanged[] =
    "the object changed while it was being downloaded";

// Which way a payload goes.
enum class Direction { kNone, kUpload, kDownload };

// For a request that only has headers, and whose answer isn't known in advance.
struct NoPayload {};
// The body of a PUT or POST.
struct HttpUpload {
  const void* data;
  size_t size;
};
// The body of a 2xx response to a GET, which must have exactly this size.
struct HttpDownload {
  void* data;
  size_t size;
};
// For GET and PUT: the server moves the payload itself, and the HTTP bodies are
// empty.
struct RdmaTransfer {
  std::string token;
  // More than 0.
  size_t size;
};
// What moves with a request besides its headers. The memory must stay valid
// until the request is finished. It may be null if the size is 0. An empty
// object is not the same as no payload: its size is known, and any data would
// be an error.
using Payload = std::variant<NoPayload, HttpUpload, HttpDownload, RdmaTransfer>;

// A request to an S3 server.
struct S3Request {
  // GET, PUT, POST, HEAD or DELETE.
  std::string method;
  std::string bucket;
  // Raw bytes, as in the query. Empty for a request about the bucket itself.
  std::string key;
  NamedTexts query;
  NamedTexts headers;
  Payload payload;
  // The request fails if no data moves on its connection for so long, however
  // long it takes as a whole. Data that moves by RDMA isn't seen here.
  int patience_seconds = 60;
  // How much is kept of a body that isn't the payload.
  size_t max_body = 64 * kKib;
};

// The statuses of HTTP that mean something special here.
inline constexpr int kHttpOk = 200;
inline constexpr int kHttpPartialContent = 206;
inline constexpr int kHttpForbidden = 403;
inline constexpr int kHttpNotFound = 404;
inline constexpr int kHttpRequestTimeout = 408;
inline constexpr int kHttpPreconditionFailed = 412;
inline constexpr int kHttpTooManyRequests = 429;
inline constexpr int kHttpInternalServerError = 500;
inline constexpr int kHttpBadGateway = 502;
inline constexpr int kHttpServiceUnavailable = 503;
inline constexpr int kHttpGatewayTimeout = 504;
// Returns true for any 2xx.
constexpr bool IsSuccessStatus(int status) { return status / 100 == 2; }

// Returns true if the payload moves by RDMA.
bool UsesRdma(const S3Request& request);

// What one of S3's error documents says. Either can be empty.
struct ServerError {
  std::string code;
  std::string message;

  // Returns both for the user, and never an empty string.
  std::string Text() const;
};

// Returns the error that the body of a response states, or nothing if it isn't
// one of S3's error documents.
std::optional<ServerError> ParseServerError(const std::string& body);

// What came back for a request, or why nothing did.
struct S3Response {
  // False if there was no connection. Then the server knows nothing of the
  // request.
  bool sent = true;
  CURLcode curl = CURLE_OK;
  std::string curl_error;
  // The HTTP status, or 0 without a response.
  int status = 0;
  // By lower-case name. Several headers with the same name become one, with a
  // comma between their values.
  StringMap headers;
  // Empty if it was the payload.
  std::string body;
  // How many bytes of the payload came over HTTP.
  size_t downloaded = 0;
  // The time from S3Connection::Start() to Finish().
  double seconds = 0;
  std::string server_ip;
  // What went over the connection before the bodies. Only with -v, and without
  // secrets.
  std::string request_head;
  std::string response_head;

  // Returns true for any 2xx. That says nothing about the operation: S3 can
  // report an error in the body of a success.
  bool HttpSucceeded() const {
    return curl == CURLE_OK && IsSuccessStatus(status);
  }
  // Returns the value of a header, or an empty string. The name can have any
  // case.
  std::string Header(const std::string& name) const;
  // Returns one line for the user, or an empty string if HttpSucceeded().
  std::string ErrorText() const;
};

// Returns an empty string if the request succeeded and all of its payload
// moved, otherwise the reason, for the user.
std::string PayloadProblem(const S3Request& request,
                           const S3Response& response);
// Does the same for a payload of `size` bytes that had to move by RDMA.
std::string RdmaProblem(const S3Response& response, Direction direction,
                        uint64_t size);

}  // namespace verbs3

#endif  // VERBS3_S3_MESSAGE_H_
