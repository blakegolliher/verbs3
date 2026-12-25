// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <atomic>
#include <cstdint>
#include <curl/curl.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "util.h"

namespace verbs3 {

using StringMap = std::map<std::string, std::string>;
using StringPairs = std::vector<std::pair<std::string, std::string>>;

struct Endpoint {
    bool tls = false;
    std::string host; // as the user wrote it
    int port = 0;
    std::vector<std::string> ips;
    std::string Authority() const { return port == (tls ? 443 : 80) ? host : host + ":" + std::to_string(port); }
};

// One way to reach a server
struct Path {
    size_t endpoint = 0; // index into S3Config::endpoints
    std::string ip{};
    size_t nic = 0;       // for callers, not used here
    std::string source{}; // the local IPv4 address that connections have to use, empty: any
};

struct S3Config {
    std::vector<Endpoint> endpoints;
    std::vector<Path> paths;
    std::string region;
    std::string access_key, secret_key, session_token; // the token may be empty
    std::string ca_file;                             // empty: libcurl's default
    bool insecure = false;                          // don't check TLS certificates
    int verbose = 0;
};

// The arguments are the command-line flags, empty if not given. Throws Error.
S3Config LoadS3Config(const std::string& endpoint, const std::string& profile, const std::string& region);

// What moves with a request besides its headers. The memory must stay valid until the request is finished. It may be null
// if the size is 0. An empty object is not the same as no payload: its size is known, and any data would be an error.
struct NoPayload {};
struct HttpUpload { // the body of a PUT or POST
    const void* data;
    size_t size;
};
struct HttpDownload { // the body of a 2xx response to a GET, which must have exactly this size
    void* data;
    size_t size;
};
struct RdmaTransfer { // for GET and PUT: the server moves the payload itself, and the HTTP bodies are empty
    std::string token;
    size_t size; // more than 0
};
using Payload = std::variant<NoPayload, HttpUpload, HttpDownload, RdmaTransfer>;

struct S3Request {
    std::string method; // GET, PUT, POST, HEAD or DELETE
    std::string bucket;
    std::string key; // raw bytes, like the query; may be empty
    StringPairs query, headers;
    Payload payload;
    size_t max_body = 64 * 1024; // how much is kept of a body that isn't the payload
};

struct ServerError {
    std::string code, message;
    std::string Text() const { return message.empty() ? code : code + ": " + message; }
};
// The error that the body of a response states, if it is one of S3's error documents
std::optional<ServerError> ParseServerError(const std::string& body);

struct S3Response {
    CURLcode curl = CURLE_OK;
    std::string curl_error;
    long status = 0;   // 0: no response
    StringMap headers; // lower-case names
    std::string body;       // unless it was the payload
    size_t downloaded = 0;  // bytes of the payload that came over HTTP
    double seconds = 0; // from Start() to Finish()
    std::string server_ip;
    std::string request_head, response_head; // only if verbose, without secrets
    // Says nothing about the operation: S3 can report an error in the body of a success.
    bool HttpSucceeded() const { return curl == CURLE_OK && status / 100 == 2; }
    std::string Header(const std::string& name) const; // empty if it isn't there, in any case of letters
    std::string ErrorText() const; // one line for the user, empty if HttpSucceeded()
};

struct SigningKey {
    std::string date, key; // deriving a key is expensive, and it is valid for a whole day
};
// Signature Version 4: the value of the Authorization header. Path and query must be encoded as in the URL. All of the
// headers are signed. Their names are in lower case, and x-amz-date and x-amz-content-sha256 must be among them.
std::string Authorization(const S3Config& cfg, SigningKey& cache, const std::string& method, const std::string& path,
                          const std::string& query, const StringMap& headers);

// One connection, which carries one request at a time and stays open in between
class S3Conn {
public:
    S3Conn(const S3Config& cfg, size_t index); // index modulo the number of paths picks the path. Throws Error.
    ~S3Conn() = default;
    S3Conn(const S3Conn&) = delete;
    S3Conn& operator=(const S3Conn&) = delete;
    // An error of the server or the network is a part of the response. Throws Error if there is not even a request.
    S3Response Run(const S3Request& req) { return Finish(curl_easy_perform(Start(req))); }
    // The same in two steps, for curl_multi. The request must stay valid in between. Throws Error also if the payload
    // doesn't suit the method.
    CURL* Start(const S3Request& req);
    S3Response Finish(CURLcode result);
    CURL* handle() const { return curl_.get(); }
    // Once the flag is true or the time (see Now()) is over, requests that only read end within a second. Others have 3
    // more seconds, which is enough for a healthy server to say what happened to them.
    void CancelOn(const std::atomic<bool>* flag) { cancel_flag_ = flag; }
    void CancelAt(double time) { deadline_ = time; }
    bool Cancelled() const { return (cancel_flag_ && *cancel_flag_) || Now() >= deadline_; }
    void Pause(double seconds); // returns early if cancelled
    double busy_seconds() const { return busy_; } // how long all requests and pauses took so far
    bool verbose() const { return cfg_.verbose > 0; }
    const Path& path() const { return route_; }

private:
    void CheckLocalAddress();

    using HeaderList = std::unique_ptr<curl_slist, void (*)(curl_slist*)>;
    struct Cleanup {
        void operator()(CURL* easy) const { curl_easy_cleanup(easy); }
    };

    static void Append(HeaderList& list, const std::string& line);
    template<typename T> void Set(CURLoption option, T value);
    // The steps of Start(): what is signed, and what libcurl has to know
    struct Target;
    const Endpoint& endpoint() const { return cfg_.endpoints.at(route_.endpoint); }
    StringMap SignedHeaders(const S3Request& req, const Target& target);
    void SetHeaders(const StringMap& headers);
    void Configure(const S3Request& req, const Target& target);

    // libcurl calls these. No exception can pass through it, so they are caught here, and Finish() reports them.
    template<typename Function> size_t Contain(Function function) noexcept;
    static size_t OnHeader(char* data, size_t size, size_t count, void* self);
    static size_t OnBody(char* data, size_t size, size_t count, void* self);
    static int OnProgress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t);
    static int OnDebug(CURL*, curl_infotype type, char* data, size_t size, void* self);
    void AddHeader(const std::string& line);
    bool AddBody(const char* data, size_t size); // false: this is not what we asked for

    const S3Config& cfg_;
    const Path& route_;
    // libcurl keeps pointers to these, so they are above the handle
    HeaderList connect_to_, header_list_;
    char error_buffer_[CURL_ERROR_SIZE] = "";
    std::unique_ptr<CURL, Cleanup> curl_;
    SigningKey signing_key_;
    const std::atomic<bool>* cancel_flag_ = nullptr;
    double deadline_ = std::numeric_limits<double>::infinity();
    // The request in flight, when it started, and when it noticed that it is cancelled
    const S3Request* request_ = nullptr;
    S3Response response_;
    double started_ = 0, cancel_seen_ = 0;
    double busy_ = 0;
    bool callback_failed_ = false;
};

std::string UriEncode(const std::string& s, bool keep_slash);
// Empty if the request succeeded and all of its payload moved, otherwise the reason, for the user
std::string PayloadProblem(const S3Request& q, const S3Response& r);
// The same for a payload of `size` bytes that had to move by RDMA
std::string RdmaProblem(const S3Response& r, bool put, uint64_t size);

} // namespace verbs3
