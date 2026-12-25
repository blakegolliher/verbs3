// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string_view>

#include "protocol.h"
#include "xml.h"

namespace verbs3 {

std::optional<ServerError> ParseServerError(const std::string& body) {
  const auto root = ParseXml(body);
  if (!root || root->name != "Error") {
    return {};
  }
  return ServerError{root->Value("Code"), root->Value("Message")};
}

std::string S3Response::Header(const std::string& name) const {
  const auto found = headers.find(ToLower(name));
  return found == headers.end() ? "" : found->second;
}

std::string S3Response::ErrorText() const {
  if (HttpSucceeded()) {
    return "";
  }
  std::string text = StrFormat("HTTP %ld", status);
  if (status == 0 || status / 100 == 2) {
    text = "server " + server_ip + ": " +
           FirstNonEmpty(
               {curl_error, curl ? curl_easy_strerror(curl) : "no response"});
  } else {
    if (const auto stated = ParseServerError(body)) {
      text += ", " + stated->Text();
    } else if (status == 403) {
      // the response to a HEAD has no body that explains it
      text += ": wrong credentials or no permission";
    } else if (status == 404) {
      text += ": not found";
    }
    // we ask for a certain version only when we download it in parts
    if (status == 412) {
      text += " (the object changed while it was being downloaded)";
    }
  }
  std::replace_if(
      text.begin(), text.end(),
      [](unsigned char c) { return c < 32 || c == 127; }, ' ');
  return text;
}

std::string RdmaProblem(const S3Response& r, bool put, uint64_t size) {
  const std::string reply = r.Header("x-amz-rdma-reply");
  const RdmaReply meaning = ClassifyReply(reply);
  if (meaning == RdmaReply::kDeclined) {
    return "the server declined RDMA" +
           (r.status / 100 == 2 ? "" : " (" + r.ErrorText() + ")");
  }
  // OnBody() ends the transfer if the object comes over HTTP. The cause is the
  // ignored token then, not the transport.
  const bool object_in_body =
      r.status / 100 == 2 && r.curl == CURLE_WRITE_ERROR;
  if (!r.HttpSucceeded() &&
      !(object_in_body && meaning == RdmaReply::kAbsent)) {
    return r.ErrorText();
  }
  if (meaning == RdmaReply::kAbsent) {
    return std::string(
               "the server doesn't support RDMA, it ignored the RDMA token") +
           (put ? ". It probably stored an empty object" : "");
  }
  if (meaning == RdmaReply::kFailed) {
    return "the RDMA transfer failed, the server's reply is '" + reply + "'";
  }

  const auto moved = r.headers.find("x-amz-rdma-bytes-transferred");
  if (moved == r.headers.end()) {
    return put ? "" : "the server didn't say how many bytes it moved by RDMA";
  }
  if (moved->second != std::to_string(size)) {
    return "the server moved '" + moved->second +
           "' bytes by RDMA instead of " + std::to_string(size);
  }
  return "";
}

std::string PayloadProblem(const S3Request& q, const S3Response& r) {
  if (const auto* rdma = std::get_if<RdmaTransfer>(&q.payload)) {
    return RdmaProblem(r, q.method == "PUT", rdma->size);
  }
  if (!r.HttpSucceeded()) {
    return r.ErrorText();
  }
  if (const auto* http = std::get_if<HttpDownload>(&q.payload);
      http && r.downloaded != http->size) {
    return StrFormat("got %zu bytes instead of %zu", r.downloaded, http->size);
  }
  return "";
}

// Nobody may be able to replay or forge a request from a log
static std::string WithoutSecrets(const std::string& head) {
  std::istringstream in(head);
  std::string out;
  for (std::string line; std::getline(in, line); out += line + "\n") {
    for (const char* secret : {"authorization:", "x-amz-security-token:"}) {
      if (ToLower(line).starts_with(secret)) {
        line = std::string(secret) + " [removed]\r";
      }
    }
  }
  return out;
}

void S3Conn::Append(HeaderList& list, const std::string& line) {
  curl_slist* const longer = curl_slist_append(list.get(), line.c_str());
  if (!longer) {  // the list is as it was
    throw Error("libcurl can't store a header: not enough memory");
  }
  (void)list.release();  // it is a part of the longer one
  list.reset(longer);
}

template <typename T>
void S3Conn::Set(CURLoption option, T value) {
  if (const CURLcode error = curl_easy_setopt(curl_.get(), option, value);
      error != CURLE_OK) {
    throw Error(StrFormat("libcurl doesn't accept option %d: %s",
                          static_cast<int>(option), curl_easy_strerror(error)));
  }
}

S3Conn::S3Conn(const S3Config& cfg, size_t index)
    : cfg_(cfg),
      route_(cfg.paths.at(index % std::max<size_t>(1, cfg.paths.size()))),
      connect_to_(nullptr, curl_slist_free_all),
      header_list_(nullptr, curl_slist_free_all) {
  // once, and thread-safe
  static const CURLcode kInitialized = curl_global_init(CURL_GLOBAL_DEFAULT);
  curl_.reset(kInitialized == CURLE_OK ? curl_easy_init() : nullptr);
  if (!curl_) {
    throw Error("can't initialize libcurl");
  }
  ConfigureConnection();
  ConfigureCallbacks();
}

// What stays the same for all requests
void S3Conn::ConfigureConnection() {
  const std::pair<CURLoption, long> settings[] = {
      {CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1},
      {CURLOPT_PATH_AS_IS, 1},  // "/../" is a part of the key
      {CURLOPT_NOSIGNAL, 1},
      {CURLOPT_TCP_NODELAY, 1},
      {CURLOPT_TCP_KEEPALIVE, 1},
      {CURLOPT_CONNECTTIMEOUT, 5},
      {CURLOPT_SSL_VERIFYPEER, cfg_.insecure ? 0 : 1},
      {CURLOPT_SSL_VERIFYHOST, cfg_.insecure ? 0 : 2},
  };
  for (const auto& [option, value] : settings) {
    Set(option, value);
  }
  Set(CURLOPT_PROXY, "");  // overrides the environment
  // Connects to our address whatever the host is, and to the same port. URL,
  // Host and TLS keep the host name.
  Append(connect_to_, "::" + route_.ip + ":");
  Set(CURLOPT_CONNECT_TO, connect_to_.get());
  // Without "host!" in front of it: with that, libcurl 8.9 and some later
  // versions reuse connections that have another local address
  if (!route_.source.empty()) {
    Set(CURLOPT_INTERFACE, route_.source.c_str());
  }
  if (!cfg_.ca_file.empty()) {
    Set(CURLOPT_CAINFO, cfg_.ca_file.c_str());
    // trust only this file
    Set(CURLOPT_CAPATH, static_cast<const char*>(nullptr));
  }
}

// Older versions of libcurl tell only the debug callback about a request, and
// only once it is sent. So OnSend() can't stop the second one there, but
// Finish() still discards the answer.
#if LIBCURL_VERSION_NUM >= 0x075000  // 7.80
static constexpr bool kDebugCountsSends = false;
#else
static constexpr bool kDebugCountsSends = true;
#endif

void S3Conn::ConfigureCallbacks() {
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
  Set(CURLOPT_XFERINFOFUNCTION, OnProgress);
  Set(CURLOPT_NOPROGRESS, 0L);  // else it isn't called
  Set(CURLOPT_DEBUGFUNCTION, OnDebug);
  // else it isn't called
  Set(CURLOPT_VERBOSE, cfg_.verbose || kDebugCountsSends ? 1L : 0L);
  Set(CURLOPT_ERRORBUFFER, error_buffer_);
}

// It may be empty
static bool HasBody(const S3Request& req) {
  return req.method == "PUT" || req.method == "POST";
}

// libcurl would leave such a payload out, or put it where nobody looks for it
static void CheckPayload(const S3Request& req) {
  bool possible = true;
  if (const auto* p = std::get_if<HttpUpload>(&req.payload)) {
    possible = HasBody(req) && (p->data || p->size == 0);
  }
  if (const auto* p = std::get_if<HttpDownload>(&req.payload)) {
    possible = req.method == "GET" && (p->data || p->size == 0);
  }
  if (const auto* p = std::get_if<RdmaTransfer>(&req.payload)) {
    possible = (req.method == "GET" || req.method == "PUT") && p->size > 0 &&
               !p->token.empty();
  }
  if (!possible) {
    throw Error("a " + req.method + " request can't carry this payload");
  }
}

static size_t PayloadSize(const Payload& payload) {
  if (const auto* p = std::get_if<HttpUpload>(&payload)) {
    return p->size;
  }
  if (const auto* p = std::get_if<HttpDownload>(&payload)) {
    return p->size;
  }
  if (const auto* p = std::get_if<RdmaTransfer>(&payload)) {
    return p->size;
  }
  return 0;
}

void S3Conn::SetHeaders(const StringMap& headers) {
  HeaderList list(nullptr, curl_slist_free_all);
  Append(list, "Expect:");  // this form removes libcurl's own header
  for (const auto& [name, value] : headers) {
    Append(list, value.empty() ? name + ";" : name + ": " + value);
  }
  Set(CURLOPT_HTTPHEADER, list.get());
  // frees the list of the request before, which libcurl could still access
  // until now
  header_list_ = std::move(list);
}

// The request line in the form that is signed, which must be the form that is
// sent
struct S3Conn::Target {
  std::string path, query;  // encoded, the query without a '?'
};

// In the form that x-amz-date needs
static std::string CurrentTime() {
  char text[32];
  const time_t seconds = time(nullptr);
  tm utc{};
  strftime(text, sizeof text, "%Y%m%dT%H%M%SZ", gmtime_r(&seconds, &utc));
  return text;
}

// The hash of the body, or that there is none. Hashing a large body would make
// TCP look slower than it is, and RDMA moves data that isn't in the body.
static std::string ContentHash(const Payload& payload) {
  constexpr size_t kMaxHashed = 1 << 20;
  const auto* const upload = std::get_if<HttpUpload>(&payload);
  const size_t size = upload ? upload->size : 0;
  if (std::holds_alternative<RdmaTransfer>(payload) || size > kMaxHashed) {
    return "UNSIGNED-PAYLOAD";
  }
  return Sha256Hex(size ? upload->data : "", size);
}

StringMap S3Conn::SignedHeaders(const S3Request& req, const Target& target) {
  StringMap headers;
  for (const auto& [name, value] : req.headers) {
    if (const auto [it, added] = headers.emplace(ToLower(name), Trim(value));
        !added) {
      it->second += "," + Trim(value);
    }
  }
  if (HasBody(req)) {
    headers.emplace("content-type", "application/octet-stream");
  }
  headers["x-amz-content-sha256"] = ContentHash(req.payload);
  headers["x-amz-date"] = CurrentTime();
  // not left to libcurl, because what is signed must be what is sent
  headers["host"] = endpoint().Authority();
  if (!cfg_.session_token.empty()) {
    headers["x-amz-security-token"] = cfg_.session_token;
  }
  if (const auto* rdma = std::get_if<RdmaTransfer>(&req.payload)) {
    headers["x-amz-rdma-token"] = rdma->token;
  }
  headers["authorization"] = Authorization(cfg_, signing_key_, req.method,
                                           target.path, target.query, headers);
  return headers;
}

// Tells libcurl everything that differs between requests. All of it is set
// every time, so nothing is left of the request before.
void S3Conn::Configure(const S3Request& req, const Target& target) {
  const std::string url = (endpoint().tls ? "https://" : "http://") +
                          endpoint().Authority() + target.path;
  Set(CURLOPT_URL,
      (target.query.empty() ? url : url + "?" + target.query).c_str());

  const auto* const upload = std::get_if<HttpUpload>(&req.payload);
  const size_t body_size = upload ? upload->size : 0;
  Set(CURLOPT_HTTPGET, 1L);  // also undoes the settings for a body or HEAD
  if (HasBody(req)) {
    Set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body_size));
    // libcurl doesn't copy it. Null would make it ask a callback for the data.
    Set(CURLOPT_POSTFIELDS, body_size ? upload->data : "");
  } else if (req.method == "HEAD") {
    Set(CURLOPT_NOBODY, 1L);
  }
  Set(CURLOPT_CUSTOMREQUEST, req.method.c_str());

  // Large buffers make TCP fast, but they are a waste for the many requests
  // that have no body
  const auto* const download = std::get_if<HttpDownload>(&req.payload);
  const long receive_size = download ? static_cast<long>(download->size) : 0;
  Set(CURLOPT_UPLOAD_BUFFERSIZE,
      std::clamp(static_cast<long>(body_size), 64L << 10, 2L << 20));
  Set(CURLOPT_BUFFERSIZE, std::clamp(receive_size, 16L << 10,
                                     static_cast<long>(CURL_MAX_READ_SIZE)));
  // Enough for 10 MB/s
  Set(CURLOPT_TIMEOUT_MS,
      static_cast<long>(60000 + PayloadSize(req.payload) / 10000));
}

CURL* S3Conn::Start(const S3Request& req) {
  CheckPayload(req);
  request_ = &req;
  response_ = {};
  response_.server_ip = route_.ip;
  cancel_seen_ = 0;
  error_buffer_[0] = '\0';
  sends_ = 0;
  callback_failed_ = false;

  const std::string key = req.key.empty() ? "" : "/" + UriEncode(req.key, true);
  const Target target{"/" + UriEncode(req.bucket, false) + key,
                      CanonicalQuery(req.query)};
  SetHeaders(SignedHeaders(req, target));
  Configure(req, target);
  started_ = Now();
  return curl_.get();
}

S3Response S3Conn::Finish(CURLcode result) {
  if (sends_ > 1) {  // an answer to the second one says nothing about the first
    result = CURLE_GOT_NOTHING;
    response_ = {};
    response_.server_ip = route_.ip;
  }
  response_.sent = sends_ > 0;
  response_.curl = callback_failed_ ? CURLE_OUT_OF_MEMORY : result;
  if (response_.curl != result) {
    response_.curl_error =
        "there was not enough memory for the server's answer";
  }
  if (result == CURLE_GOT_NOTHING) {
    response_.curl_error = "the server closed the connection without an answer";
  } else if (result != CURLE_OK) {
    response_.curl_error = FirstNonEmpty(
        {response_.curl_error, error_buffer_, curl_easy_strerror(result)});
  }
  if (response_.status < 200) {  // the connection broke after a 100 Continue
    response_.status = 0;
    response_.headers.clear();
  }
  if (result == CURLE_INTERFACE_FAILED) {
    response_.curl_error = "can't connect from the local address " +
                           route_.source + ": " + response_.curl_error;
  }
  CheckLocalAddress();
  response_.seconds = Now() - started_;
  busy_ += response_.seconds;
  response_.request_head = WithoutSecrets(response_.request_head);
  response_.response_head = WithoutSecrets(response_.response_head);
  return std::move(response_);
}

// Another local address can mean another NIC. Then the reply says nothing about
// the RDMA data, see route.h.
void S3Conn::CheckLocalAddress() {
  const char* used = nullptr;
  if (curl_easy_getinfo(curl_.get(), CURLINFO_LOCAL_IP, &used) != CURLE_OK ||
      !used || !*used) {
    return;  // it never connected
  }
  if (route_.source.empty() || route_.source == used) {
    return;
  }
  response_.curl = CURLE_INTERFACE_FAILED;
  response_.curl_error = std::string("the connection uses the local address ") +
                         used + " instead of " + route_.source;
}

template <typename Function>
size_t S3Conn::Contain(Function function) noexcept {
  try {
    return function();
  } catch (...) {
    callback_failed_ = true;
    return 0;  // ends the transfer
  }
}

// libcurl calls this before it sends a request, and does so again if a
// connection that worked before closes without an answer. But by then the
// server can have done what the request asks for, or it is still at it and uses
// the RDMA buffer.
int S3Conn::OnSend(void* self, char*, char*, int, int) {
  S3Conn& c = *static_cast<S3Conn*>(self);
  return ++c.sends_ > 1;  // true ends the request
}

size_t S3Conn::OnHeader(char* data, size_t size, size_t count, void* self) {
  S3Conn& c = *static_cast<S3Conn*>(self);
  return c.Contain([&] {
    c.AddHeader(std::string(data, size * count));
    return size * count;
  });
}

void S3Conn::AddHeader(const std::string& line) {
  if (line.starts_with("HTTP/")) {
    // a new response, the one before was a 100 Continue
    sscanf(line.c_str(), "HTTP/%*s %ld", &response_.status);
    response_.headers.clear();
    response_.response_head.clear();
  } else if (const size_t colon = line.find(':'); colon != line.npos) {
    const auto [header, added] = response_.headers.emplace(
        ToLower(Trim(line.substr(0, colon))), Trim(line.substr(colon + 1)));
    if (!added) {  // It means the same as a list, see RFC 9110, section 5.3.
      header->second += ", " + Trim(line.substr(colon + 1));
    }
  }
  if (cfg_.verbose) {
    response_.response_head += line;
  }
}

size_t S3Conn::OnBody(char* data, size_t size, size_t count, void* self) {
  S3Conn& c = *static_cast<S3Conn*>(self);
  return c.Contain(
      [&] { return c.AddBody(data, size * count) ? size * count : 0; });
}

bool S3Conn::AddBody(const char* data, size_t size) {
  S3Response& r = response_;
  const bool success = r.status / 100 == 2;  // else the body is a message
  if (success && std::holds_alternative<RdmaTransfer>(request_->payload) &&
      size + r.body.size() > request_->max_body) {
    r.curl_error = "the server sent the object over HTTP instead of RDMA";
    return false;
  }
  const auto* download =
      success ? std::get_if<HttpDownload>(&request_->payload) : nullptr;
  if (!download) {
    r.body.append(data, std::min(size, request_->max_body - r.body.size()));
    return true;
  }
  if (size > download->size - r.downloaded) {
    r.curl_error = StrFormat("the server sent more than the expected %zu bytes",
                             download->size);
    return false;
  }
  memcpy(static_cast<char*>(download->data) + r.downloaded, data, size);
  r.downloaded += size;
  return true;
}

int S3Conn::OnProgress(void* self, curl_off_t, curl_off_t, curl_off_t,
                       curl_off_t) {
  S3Conn& c = *static_cast<S3Conn*>(self);
  if (!c.Cancelled()) {
    return 0;
  }
  if (c.cancel_seen_ == 0) {
    c.cancel_seen_ = Now();
  }
  const bool only_reads =
      c.request_->method == "GET" || c.request_->method == "HEAD";
  if (!only_reads && Now() - c.cancel_seen_ < 3) {
    return 0;
  }
  c.response_.curl_error = "cancelled";  // short enough to need no memory
  return 1;
}

void S3Conn::Pause(double seconds) {
  const double start = Now(), end = start + seconds;
  for (double left = seconds; left > 0 && !Cancelled(); left = end - Now()) {
    usleep(static_cast<useconds_t>(std::min(left, 0.02) * 1e6) + 1);
  }
  busy_ += Now() - start;
}

int S3Conn::OnDebug(CURL*, curl_infotype type, char* data, size_t size,
                    void* self) {
  S3Conn& c = *static_cast<S3Conn*>(self);
  if (type != CURLINFO_HEADER_OUT) {
    return 0;
  }
  const std::string_view text(data, size);
  // The head can come in several pieces
  if (kDebugCountsSends && text.starts_with(c.request_->method)) {
    c.sends_++;
  }
  if (c.cfg_.verbose) {
    c.Contain([&] {
      c.response_.request_head += text;
      return size;
    });
  }
  return 0;
}

}  // namespace verbs3
