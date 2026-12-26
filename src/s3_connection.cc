// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_connection.h"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include "response_parser.h"
#include "s3_config.h"
#include "s3_message.h"
#include "util.h"
#include "wire_request.h"

namespace verbs3 {
namespace {

// The type of most of libcurl's numbers.
using CurlLong = long;  // NOLINT(runtime/int,google-runtime-int)

// A server that is there answers much sooner.
constexpr CurlLong kConnectTimeoutSeconds = 5;

// How long a request that may change something can go on after it was
// cancelled.
constexpr double kCancelGraceSeconds = 3;

// Older versions of libcurl tell only the debug callback about a request, and
// only once it is sent. So OnSend() can't stop the second one there, but
// Finish() still discards the answer.
#if LIBCURL_VERSION_NUM >= 0x075000  // 7.80
constexpr bool kDebugCountsSends = false;
#else
constexpr bool kDebugCountsSends = true;
#endif

// Throws Error if the method can't carry the payload. libcurl would leave it
// out, or put it where nobody looks for it.
void CheckPayload(const S3Request& request) {
  const std::string& method = request.method;
  bool is_possible = true;
  if (const auto* const upload = std::get_if<HttpUpload>(&request.payload)) {
    is_possible =
        HasBody(request) && (upload->data != nullptr || upload->size == 0);
  } else if (const auto* const download =
                 std::get_if<HttpDownload>(&request.payload)) {
    is_possible =
        method == "GET" && (download->data != nullptr || download->size == 0);
  } else if (const auto* const rdma =
                 std::get_if<RdmaTransfer>(&request.payload)) {
    is_possible = (method == "GET" || method == "PUT") && rdma->size > 0 &&
                  !rdma->token.empty();
  }
  if (!is_possible) {
    throw Error("a " + method + " request can't carry this payload");
  }
}

// Returns the head of a request or response without the parts that would allow
// to replay or forge a request.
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

}  // namespace

// ---- Setting up -------------------------------------------------------------

S3Connection::S3Connection(const S3Config* config, size_t index)
    : config_(config),
      path_(
          config->paths.at(index % std::max<size_t>(1, config->paths.size()))),
      signer_(config) {
  // This happens once, and other threads wait for it.
  static const CURLcode kInitialized = curl_global_init(CURL_GLOBAL_DEFAULT);
  easy_.reset(kInitialized == CURLE_OK ? curl_easy_init() : nullptr);
  if (!easy_) {
    throw Error("can't initialize libcurl");
  }
  ConfigureConnection();
  ConfigureTls();
  ConfigureCallbacks();
}

void S3Connection::Append(HeaderList& list, const std::string& line) {
  curl_slist* const longer = curl_slist_append(list.get(), line.c_str());
  if (longer == nullptr) {  // The list is as it was.
    throw Error("libcurl can't store a header: not enough memory");
  }
  static_cast<void>(list.release());  // It is a part of the longer one.
  list.reset(longer);
}

template <typename Value>
void S3Connection::Set(CURLoption option, Value value) {
  const CURLcode error = curl_easy_setopt(easy_.get(), option, value);
  if (error != CURLE_OK) {
    throw Error(StrFormat("libcurl doesn't accept option %d: %s",
                          static_cast<int>(option), curl_easy_strerror(error)));
  }
}

void S3Connection::ConfigureConnection() {
  Set(CURLOPT_HTTP_VERSION, CurlLong{CURL_HTTP_VERSION_1_1});
  Set(CURLOPT_PATH_AS_IS, 1L);  // "/../" is a part of the key.
  Set(CURLOPT_NOSIGNAL, 1L);
  Set(CURLOPT_TCP_NODELAY, 1L);
  Set(CURLOPT_TCP_KEEPALIVE, 1L);
  Set(CURLOPT_CONNECTTIMEOUT, kConnectTimeoutSeconds);
  Set(CURLOPT_PROXY, "");  // Overrides the environment.
  // Connects to our address whatever the host is, and to the same port. URL,
  // Host and TLS keep the host name.
  Append(connect_to_, "::" + path_.ip + ":");
  Set(CURLOPT_CONNECT_TO, connect_to_.get());
  // Without "host!" in front of it: with that, libcurl 8.9 and some later
  // versions reuse connections that have another local address.
  if (!path_.source.empty()) {
    Set(CURLOPT_INTERFACE, path_.source.c_str());
  }
}

void S3Connection::ConfigureTls() {
  Set(CURLOPT_SSL_VERIFYPEER, config_->insecure ? 0L : 1L);
  Set(CURLOPT_SSL_VERIFYHOST, config_->insecure ? 0L : 2L);
  if (!config_->ca_file.empty()) {
    Set(CURLOPT_CAINFO, config_->ca_file.c_str());
    // Trusts only this file.
    Set(CURLOPT_CAPATH, static_cast<const char*>(nullptr));
  }
}

void S3Connection::ConfigureCallbacks() {
  for (const CURLoption option : {CURLOPT_HEADERDATA, CURLOPT_WRITEDATA,
                                  CURLOPT_XFERINFODATA, CURLOPT_DEBUGDATA}) {
    Set(option, this);
  }
#if LIBCURL_VERSION_NUM >= 0x075000
  Set(CURLOPT_PREREQDATA, this);
  Set(CURLOPT_PREREQFUNCTION, OnSend);
#endif
  Set(CURLOPT_HEADERFUNCTION, OnHeader);
  Set(CURLOPT_WRITEFUNCTION, OnBody);
  // Without these two settings, libcurl doesn't call OnProgress() and
  // OnDebug().
  Set(CURLOPT_NOPROGRESS, 0L);
  Set(CURLOPT_VERBOSE, IsVerbose() || kDebugCountsSends ? 1L : 0L);
  Set(CURLOPT_XFERINFOFUNCTION, OnProgress);
  Set(CURLOPT_DEBUGFUNCTION, OnDebug);
  Set(CURLOPT_ERRORBUFFER, error_buffer_);
}

// ---- Starting a request -----------------------------------------------------

CURL* S3Connection::Start(const S3Request& request) {
  CheckPayload(request);
  error_buffer_[0] = '\0';
  flight_ = {};
  flight_.request = &request;
  flight_.response.server_ip = path_.ip;

  const WireRequest wire = SignRequest(
      request, *config_, config_->endpoints.at(path_.endpoint), signer_);
  Set(CURLOPT_URL, wire.url.c_str());
  SetHeaders(wire.headers);
  ConfigureMethod(request);
  ConfigureSizes(request.payload);
  // These two belong together: less than a byte per second for so long.
  Set(CURLOPT_LOW_SPEED_LIMIT, 1L);
  Set(CURLOPT_LOW_SPEED_TIME, CurlLong{request.patience_seconds});
  flight_.started_at = Now();
  return easy_.get();
}

void S3Connection::SetHeaders(const StringMap& headers) {
  HeaderList list;
  Append(list, "Expect:");  // This form removes libcurl's own header.
  for (const auto& [name, value] : headers) {
    Append(list, value.empty() ? name + ";" : name + ": " + value);
  }
  Set(CURLOPT_HTTPHEADER, list.get());
  // Frees the list of the request before, which libcurl could still access
  // until now.
  header_list_ = std::move(list);
}

void S3Connection::ConfigureMethod(const S3Request& request) {
  Set(CURLOPT_HTTPGET, 1L);  // Also undoes the settings for a body or HEAD.
  if (HasBody(request)) {
    const auto* const upload = std::get_if<HttpUpload>(&request.payload);
    const size_t size = upload != nullptr ? upload->size : 0;
    Set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(size));
    // libcurl doesn't copy the data. Null would make it ask a callback for it.
    const void* const data = size == 0 ? "" : upload->data;
    Set(CURLOPT_POSTFIELDS, data);
  } else if (request.method == "HEAD") {
    Set(CURLOPT_NOBODY, 1L);
  }
  Set(CURLOPT_CUSTOMREQUEST, request.method.c_str());
}

void S3Connection::ConfigureSizes(const Payload& payload) {
  const auto* const upload = std::get_if<HttpUpload>(&payload);
  const auto* const download = std::get_if<HttpDownload>(&payload);
  const auto sent = static_cast<CurlLong>(upload != nullptr ? upload->size : 0);
  const auto received =
      static_cast<CurlLong>(download != nullptr ? download->size : 0);
  Set(CURLOPT_UPLOAD_BUFFERSIZE,
      std::clamp(sent, CurlLong{64 * kKib}, CurlLong{2 * kMib}));
  Set(CURLOPT_BUFFERSIZE,
      std::clamp(received, CurlLong{16 * kKib}, CurlLong{CURL_MAX_READ_SIZE}));
}

// ---- Finishing a request ----------------------------------------------------

S3Response S3Connection::Finish(CURLcode result) {
  S3Response& response = flight_.response;
  if (flight_.send_count > 1) {
    // An answer to the second one says nothing about the first.
    result = CURLE_GOT_NOTHING;
    response = {};
    response.server_ip = path_.ip;
  }
  response.sent = flight_.send_count > 0;
  response.curl = result;
  ExplainFailure(result);
  if (response.status < kHttpOk) {
    // The connection broke after a 100 Continue.
    response.status = 0;
    response.headers.clear();
  }
  CheckLocalAddress();
  response.seconds = Now() - flight_.started_at;
  busy_seconds_ += response.seconds;
  response.request_head = WithoutSecrets(response.request_head);
  response.response_head = WithoutSecrets(response.response_head);
  return std::move(response);
}

void S3Connection::ExplainFailure(CURLcode result) {
  S3Response& response = flight_.response;
  if (flight_.callback_failed) {
    response.curl = CURLE_OUT_OF_MEMORY;
    response.curl_error = "there was not enough memory for the server's answer";
  } else if (result == CURLE_GOT_NOTHING) {
    response.curl_error = "the server closed the connection without an answer";
  } else if (result != CURLE_OK) {
    response.curl_error = FirstNonEmpty(
        {response.curl_error, error_buffer_, curl_easy_strerror(result)});
  }
  if (result == CURLE_INTERFACE_FAILED) {
    response.curl_error = "can't connect from the local address " +
                          path_.source + ": " + response.curl_error;
  }
}

void S3Connection::CheckLocalAddress() {
  const char* used = nullptr;
  const CURLcode error =
      curl_easy_getinfo(easy_.get(), CURLINFO_LOCAL_IP, &used);
  const bool was_connected =
      error == CURLE_OK && used != nullptr && *used != '\0';
  if (!was_connected || path_.source.empty() || path_.source == used) {
    return;
  }
  flight_.response.curl = CURLE_INTERFACE_FAILED;
  flight_.response.curl_error =
      std::string("the connection uses the local address ") + used +
      " instead of " + path_.source;
}

void S3Connection::Pause(double seconds) {
  // After each step, this looks whether it is cancelled.
  constexpr double kMaxStepSeconds = 0.02;
  const double start = Now();
  double left = seconds;
  while (left > 0 && !Cancelled()) {
    std::this_thread::sleep_for(
        std::chrono::duration<double>(std::min(left, kMaxStepSeconds)));
    left = start + seconds - Now();
  }
  busy_seconds_ += Now() - start;
}

// ---- What libcurl calls -----------------------------------------------------

template <typename Callback>
size_t S3Connection::Contain(const Callback& callback) noexcept {
  try {
    return callback();
  } catch (...) {
    flight_.callback_failed = true;
    return 0;  // This ends the transfer.
  }
}

int S3Connection::OnSend(void* self, char* /*server_ip*/, char* /*local_ip*/,
                         int /*server_port*/, int /*local_port*/) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  ++connection.flight_.send_count;
  constexpr int kGoOn = 0;   // CURL_PREREQFUNC_OK
  constexpr int kAbort = 1;  // CURL_PREREQFUNC_ABORT
  return connection.flight_.send_count == 1 ? kGoOn : kAbort;
}

size_t S3Connection::OnHeader(char* data, size_t size, size_t count,
                              void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  return connection.Contain([&] {
    AddHeadLine(std::string(data, size * count), connection.IsVerbose(),
                connection.flight_.response);
    return size * count;
  });
}

size_t S3Connection::OnBody(char* data, size_t size, size_t count, void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  return connection.Contain([&]() -> size_t {
    Flight& flight = connection.flight_;
    const bool is_expected =
        AddBodyPiece(*flight.request, data, size * count, flight.response);
    return is_expected ? size * count : 0;
  });
}

int S3Connection::OnProgress(void* self, curl_off_t /*download_total*/,
                             curl_off_t /*downloaded*/,
                             curl_off_t /*upload_total*/,
                             curl_off_t /*uploaded*/) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  if (!connection.MustEnd()) {
    return 0;
  }
  // The text is short enough to need no memory.
  connection.flight_.response.curl_error = "cancelled";
  return 1;
}

bool S3Connection::MustEnd() {
  if (!Cancelled()) {
    return false;
  }
  const double now = Now();
  if (flight_.cancelled_at == 0) {
    flight_.cancelled_at = now;
  }
  const bool only_reads =
      flight_.request->method == "GET" || flight_.request->method == "HEAD";
  return only_reads || now - flight_.cancelled_at >= kCancelGraceSeconds;
}

int S3Connection::OnDebug(CURL* /*easy*/, curl_infotype type, char* data,
                          size_t size, void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  if (type != CURLINFO_HEADER_OUT) {
    return 0;
  }
  const std::string_view text(data, size);
  // The head can come in several pieces.
  if (kDebugCountsSends &&
      text.starts_with(connection.flight_.request->method)) {
    ++connection.flight_.send_count;
  }
  if (connection.IsVerbose()) {
    connection.Contain([&] {
      connection.flight_.response.request_head += text;
      return size;
    });
  }
  return 0;
}

}  // namespace verbs3
