// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_connection.h"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#include "s3_config.h"
#include "s3_message.h"
#include "signing.h"
#include "util.h"

namespace verbs3 {
namespace {

// The type of most of libcurl's numbers.
using CurlLong = long;  // NOLINT

// How long a request that may change something can go on after it was
// cancelled.
constexpr double kCancelGraceSeconds = 3;

// A request may take this long, plus its payload at 10 MB/s.
constexpr CurlLong kBaseTimeoutMs = 60'000;
constexpr size_t kPayloadBytesPerMs = 10'000;

// The most of a body that is hashed for the signature.
constexpr size_t kMaxHashedBytes = 1 << 20;

// Older versions of libcurl tell only the debug callback about a request, and
// only once it is sent. So OnSend() can't stop the second one there, but
// Finish() still discards the answer.
#if LIBCURL_VERSION_NUM >= 0x075000  // 7.80
constexpr bool kDebugCountsSends = false;
#else
constexpr bool kDebugCountsSends = true;
#endif

// Returns true for the methods that have a body. It may be empty.
bool HasBody(const S3Request& request) {
  return request.method == "PUT" || request.method == "POST";
}

// Throws Error if the method can't carry the payload. libcurl would leave it
// out, or put it where nobody looks for it.
void CheckPayload(const S3Request& request) {
  const std::string& method = request.method;
  bool is_possible = true;
  if (const auto* upload = std::get_if<HttpUpload>(&request.payload)) {
    is_possible =
        HasBody(request) && (upload->data != nullptr || upload->size == 0);
  } else if (const auto* download =
                 std::get_if<HttpDownload>(&request.payload)) {
    is_possible =
        method == "GET" && (download->data != nullptr || download->size == 0);
  } else if (const auto* rdma = std::get_if<RdmaTransfer>(&request.payload)) {
    is_possible = (method == "GET" || method == "PUT") && rdma->size > 0 &&
                  !rdma->token.empty();
  }
  if (!is_possible) {
    throw Error("a " + method + " request can't carry this payload");
  }
}

size_t PayloadSize(const Payload& payload) {
  if (const auto* upload = std::get_if<HttpUpload>(&payload)) {
    return upload->size;
  }
  if (const auto* download = std::get_if<HttpDownload>(&payload)) {
    return download->size;
  }
  if (const auto* rdma = std::get_if<RdmaTransfer>(&payload)) {
    return rdma->size;
  }
  return 0;
}

// Returns the time in the form that x-amz-date needs.
std::string CurrentTime() {
  const time_t now = time(nullptr);
  tm utc{};
  gmtime_r(&now, &utc);
  char text[32];
  strftime(text, sizeof(text), "%Y%m%dT%H%M%SZ", &utc);
  return text;
}

// Returns the hash of the body, or the text that says that there is none.
// Hashing a large body would make TCP look slower than it is, and RDMA moves
// data that isn't in the body.
std::string ContentHash(const Payload& payload) {
  const auto* const upload = std::get_if<HttpUpload>(&payload);
  const size_t size = upload != nullptr ? upload->size : 0;
  if (std::holds_alternative<RdmaTransfer>(payload) || size > kMaxHashedBytes) {
    return "UNSIGNED-PAYLOAD";
  }
  return Sha256Hex(size == 0 ? "" : upload->data, size);
}

// Returns the head of a request or response without the parts that would allow
// to replay or forge a request.
std::string WithoutSecrets(const std::string& head) {
  if (head.empty()) {
    return "";
  }
  std::istringstream input(head);
  std::string output;
  for (std::string line; std::getline(input, line);) {
    for (const char* secret : {"authorization:", "x-amz-security-token:"}) {
      if (ToLower(line).starts_with(secret)) {
        line = std::string(secret) + " [removed]\r";
      }
    }
    output += line + "\n";
  }
  return output;
}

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
  Set(CURLOPT_CONNECTTIMEOUT, 5L);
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
  Set(CURLOPT_VERBOSE, verbose() || kDebugCountsSends ? 1L : 0L);
  Set(CURLOPT_XFERINFOFUNCTION, OnProgress);
  Set(CURLOPT_DEBUGFUNCTION, OnDebug);
  Set(CURLOPT_ERRORBUFFER, error_buffer_);
}

// ---- Starting a request -----------------------------------------------------

CURL* S3Connection::Start(const S3Request& request) {
  CheckPayload(request);
  ForgetLastRequest();
  request_ = &request;

  Target target;
  target.path = "/" + UriEncode(request.bucket);
  if (!request.key.empty()) {
    target.path += "/" + UriEncodePath(request.key);
  }
  target.query = CanonicalQuery(request.query);
  SetHeaders(SignedHeaders(request, target));
  Configure(request, target);
  started_at_ = Now();
  return easy_.get();
}

void S3Connection::ForgetLastRequest() {
  response_ = {};
  response_.server_ip = path_.ip;
  error_buffer_[0] = '\0';
  cancelled_at_ = 0;
  send_count_ = 0;
  callback_failed_ = false;
}

StringMap S3Connection::SignedHeaders(const S3Request& request,
                                      const Target& target) {
  StringMap headers;
  for (const auto& [name, value] : request.headers) {
    const auto [header, added] = headers.emplace(ToLower(name), Trim(value));
    if (!added) {
      header->second += "," + Trim(value);
    }
  }
  if (HasBody(request)) {
    headers.emplace("content-type", "application/octet-stream");
  }
  headers["x-amz-content-sha256"] = ContentHash(request.payload);
  headers["x-amz-date"] = CurrentTime();
  // This isn't left to libcurl, because what is signed must be what is sent.
  headers["host"] = endpoint().Authority();
  if (!config_->session_token.empty()) {
    headers["x-amz-security-token"] = config_->session_token;
  }
  if (const auto* rdma = std::get_if<RdmaTransfer>(&request.payload)) {
    headers["x-amz-rdma-token"] = rdma->token;
  }
  headers["authorization"] =
      signer_.Authorization(request.method, target.path, target.query, headers);
  return headers;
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

// Tells libcurl everything that differs between requests. All of it is set
// every time, so nothing is left of the request before.
void S3Connection::Configure(const S3Request& request, const Target& target) {
  std::string url = (endpoint().tls ? "https://" : "http://") +
                    endpoint().Authority() + target.path;
  if (!target.query.empty()) {
    url += "?" + target.query;
  }
  Set(CURLOPT_URL, url.c_str());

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
  ConfigureSizes(request.payload);
}

// Sets the sizes of libcurl's buffers and the time limit. Large buffers make
// TCP fast, but they are a waste for the many requests that have no body.
void S3Connection::ConfigureSizes(const Payload& payload) {
  const auto* const upload = std::get_if<HttpUpload>(&payload);
  const auto* const download = std::get_if<HttpDownload>(&payload);
  const auto sent = static_cast<CurlLong>(upload != nullptr ? upload->size : 0);
  const auto received =
      static_cast<CurlLong>(download != nullptr ? download->size : 0);
  constexpr CurlLong kKib = 1024;
  Set(CURLOPT_UPLOAD_BUFFERSIZE, std::clamp(sent, 64 * kKib, 2048 * kKib));
  Set(CURLOPT_BUFFERSIZE,
      std::clamp(received, 16 * kKib, CurlLong{CURL_MAX_READ_SIZE}));
  Set(CURLOPT_TIMEOUT_MS,
      kBaseTimeoutMs +
          static_cast<CurlLong>(PayloadSize(payload) / kPayloadBytesPerMs));
}

// ---- Finishing a request ----------------------------------------------------

S3Response S3Connection::Finish(CURLcode result) {
  if (send_count_ > 1) {
    // An answer to the second one says nothing about the first.
    result = CURLE_GOT_NOTHING;
    response_ = {};
    response_.server_ip = path_.ip;
  }
  response_.sent = send_count_ > 0;
  response_.curl = result;
  ExplainFailure(result);
  if (response_.status < 200) {
    // The connection broke after a 100 Continue.
    response_.status = 0;
    response_.headers.clear();
  }
  CheckLocalAddress();
  response_.seconds = Now() - started_at_;
  busy_seconds_ += response_.seconds;
  response_.request_head = WithoutSecrets(response_.request_head);
  response_.response_head = WithoutSecrets(response_.response_head);
  return std::move(response_);
}

void S3Connection::ExplainFailure(CURLcode result) {
  if (callback_failed_) {
    response_.curl = CURLE_OUT_OF_MEMORY;
    response_.curl_error =
        "there was not enough memory for the server's answer";
  } else if (result == CURLE_GOT_NOTHING) {
    response_.curl_error = "the server closed the connection without an answer";
  } else if (result != CURLE_OK) {
    response_.curl_error = FirstNonEmpty(
        {response_.curl_error, error_buffer_, curl_easy_strerror(result)});
  }
  if (result == CURLE_INTERFACE_FAILED) {
    response_.curl_error = "can't connect from the local address " +
                           path_.source + ": " + response_.curl_error;
  }
}

// Another local address can mean another NIC. Then the reply says nothing about
// the RDMA data, see route.h.
void S3Connection::CheckLocalAddress() {
  const char* used = nullptr;
  const CURLcode error =
      curl_easy_getinfo(easy_.get(), CURLINFO_LOCAL_IP, &used);
  const bool was_connected =
      error == CURLE_OK && used != nullptr && *used != '\0';
  if (!was_connected || path_.source.empty() || path_.source == used) {
    return;
  }
  response_.curl = CURLE_INTERFACE_FAILED;
  response_.curl_error = std::string("the connection uses the local address ") +
                         used + " instead of " + path_.source;
}

void S3Connection::Pause(double seconds) {
  // So often it looks whether it is cancelled.
  constexpr double kMaxStep = 0.02;
  const double start = Now();
  const double end = start + seconds;
  for (double left = seconds; left > 0 && !Cancelled(); left = end - Now()) {
    std::this_thread::sleep_for(
        std::chrono::duration<double>(std::min(left, kMaxStep)));
  }
  busy_seconds_ += Now() - start;
}

// ---- What libcurl calls -----------------------------------------------------

template <typename Callback>
size_t S3Connection::Contain(const Callback& callback) noexcept {
  try {
    return callback();
  } catch (...) {
    callback_failed_ = true;
    return 0;  // This ends the transfer.
  }
}

// libcurl calls this before it sends a request, and does so again if a
// connection that worked before closes without an answer. But by then the
// server can have done what the request asks for, or it is still at it and uses
// the RDMA buffer.
int S3Connection::OnSend(void* self, char* /*server_ip*/, char* /*local_ip*/,
                         int /*server_port*/, int /*local_port*/) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  ++connection.send_count_;
  constexpr int kGoOn = 0;   // CURL_PREREQFUNC_OK
  constexpr int kAbort = 1;  // CURL_PREREQFUNC_ABORT
  return connection.send_count_ == 1 ? kGoOn : kAbort;
}

size_t S3Connection::OnHeader(char* data, size_t size, size_t count,
                              void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  return connection.Contain([&] {
    connection.AddHeader(std::string(data, size * count));
    return size * count;
  });
}

void S3Connection::AddHeader(const std::string& line) {
  const size_t colon = line.find(':');
  if (line.starts_with("HTTP/")) {
    // This is a new response. The one before was a 100 Continue.
    response_.status = ParseStatusLine(line);
    response_.headers.clear();
    response_.response_head.clear();
  } else if (colon != std::string::npos) {
    const std::string value = Trim(line.substr(colon + 1));
    const auto [header, added] =
        response_.headers.emplace(ToLower(Trim(line.substr(0, colon))), value);
    if (!added) {  // It means the same as a list, see RFC 9110, section 5.3.
      header->second += ", " + value;
    }
  }
  if (verbose()) {
    response_.response_head += line;
  }
}

size_t S3Connection::OnBody(char* data, size_t size, size_t count, void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  return connection.Contain([&]() -> size_t {
    return connection.AddBody(data, size * count) ? size * count : 0;
  });
}

bool S3Connection::AddBody(const char* data, size_t size) {
  std::string& body = response_.body;
  const size_t space = request_->max_body - body.size();
  const bool is_success = response_.status / 100 == 2;
  if (is_success && UsesRdma(*request_) && size > space) {
    response_.curl_error =
        "the server sent the object over HTTP instead of RDMA";
    return false;
  }
  const auto* const download = std::get_if<HttpDownload>(&request_->payload);
  if (!is_success || download == nullptr) {  // Then the body is a message.
    body.append(data, std::min(size, space));
    return true;
  }
  if (size > download->size - response_.downloaded) {
    response_.curl_error = StrFormat(
        "the server sent more than the expected %zu bytes", download->size);
    return false;
  }
  std::memcpy(static_cast<char*>(download->data) + response_.downloaded, data,
              size);
  response_.downloaded += size;
  return true;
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
  connection.response_.curl_error = "cancelled";
  return 1;
}

bool S3Connection::MustEnd() {
  if (!Cancelled()) {
    return false;
  }
  const double now = Now();
  if (cancelled_at_ == 0) {
    cancelled_at_ = now;
  }
  const bool only_reads =
      request_->method == "GET" || request_->method == "HEAD";
  return only_reads || now - cancelled_at_ >= kCancelGraceSeconds;
}

int S3Connection::OnDebug(CURL* /*easy*/, curl_infotype type, char* data,
                          size_t size, void* self) {
  S3Connection& connection = *static_cast<S3Connection*>(self);
  if (type != CURLINFO_HEADER_OUT) {
    return 0;
  }
  const std::string_view text(data, size);
  // The head can come in several pieces.
  if (kDebugCountsSends && text.starts_with(connection.request_->method)) {
    ++connection.send_count_;
  }
  if (connection.verbose()) {
    connection.Contain([&] {
      connection.response_.request_head += text;
      return size;
    });
  }
  return 0;
}

}  // namespace verbs3
