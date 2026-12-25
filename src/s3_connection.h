// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Sends requests to an S3 server, with libcurl.
#ifndef VERBS3_S3_CONNECTION_H_
#define VERBS3_S3_CONNECTION_H_

#include <curl/curl.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <string>

#include "cancel.h"
#include "s3_config.h"
#include "s3_message.h"
#include "signing.h"
#include "util.h"

namespace verbs3 {

// One connection, which carries one request at a time and stays open in
// between. If it closes, the next request opens another one. A request that got
// no answer isn't repeated here: whether that is safe is for the caller to
// decide.
//
// Only one thread at a time may call the functions.
//
// Example:
//   S3Connection connection(&config, /*index=*/0);
//   const S3Response response = connection.Run(request);
class S3Connection {
 public:
  // Takes the path `index` modulo the number of paths. `config` must outlive
  // this. Throws Error.
  S3Connection(const S3Config* config, size_t index);
  S3Connection(const S3Connection&) = delete;
  S3Connection& operator=(const S3Connection&) = delete;
  ~S3Connection() = default;

  // Sends the request and waits for the response. An error of the server or the
  // network is a part of the response. Throws Error if the request can't be
  // started.
  S3Response Run(const S3Request& request) {
    return Finish(curl_easy_perform(Start(request)));
  }

  // These two do the same in two steps, for curl_multi. The request must stay
  // valid in between. Start() returns handle(), ready to be run. It throws
  // Error if the payload doesn't suit the method. Finish() takes the result of
  // that.
  CURL* Start(const S3Request& request);
  S3Response Finish(CURLcode result);
  // Returns the only handle of this connection, which still owns it.
  CURL* handle() const { return easy_.get(); }
  // Returns true, between Start() and Finish(), if the server can have the
  // request.
  bool sent() const { return send_count_ > 0; }

  // Once `*flag` is true or the time (see Now()) is over, requests that only
  // read end within a second. Others have 3 more seconds, which is enough for a
  // healthy server to say what happened to them. The flag must outlive this. If
  // it is null, only the time counts.
  void CancelOn(const CancelFlag* flag) { cancel_flag_ = flag; }
  void CancelAt(double time) { deadline_ = time; }
  // Returns true if one of these has happened.
  bool Cancelled() const {
    return (cancel_flag_ != nullptr && *cancel_flag_) || Now() >= deadline_;
  }

  // Waits for so many seconds, or until it is cancelled.
  void Pause(double seconds);
  // Returns how long all requests and pauses took so far.
  double busy_seconds() const { return busy_seconds_; }

  bool IsVerbose() const { return config_->verbosity > 0; }
  const Path& path() const { return path_; }

 private:
  // The request line in the form that is signed, which must be the form that is
  // sent: encoded, and the query without a '?'.
  struct Target {
    std::string path;
    std::string query;
  };

  struct EasyDeleter {
    void operator()(CURL* easy) const { curl_easy_cleanup(easy); }
  };
  struct HeaderListDeleter {
    void operator()(curl_slist* list) const { curl_slist_free_all(list); }
  };
  using HeaderList = std::unique_ptr<curl_slist, HeaderListDeleter>;

  // Adds a line to the end of the list. Throws Error.
  static void Append(HeaderList& list, const std::string& line);

  // Sets an option of libcurl, which needs a long for every number. Throws
  // Error.
  template <typename Value>
  void Set(CURLoption option, Value value);

  // ---- The steps of the constructor. All throw Error. ----

  // These set what stays the same for all requests.
  void ConfigureConnection();
  void ConfigureTls();
  void ConfigureCallbacks();

  const Endpoint& endpoint() const {
    return config_->endpoints.at(path_.endpoint);
  }

  // ---- The steps of Start(). All but the first throw Error. ----

  // Resets everything that is known about the request before.
  void ForgetLastRequest();
  // Returns all headers of the request, including the signature.
  StringMap SignedHeaders(const S3Request& request, const Target& target);
  // Makes libcurl send exactly these headers.
  void SetHeaders(const StringMap& headers);
  // Tells libcurl everything else that differs between requests. All of it is
  // set every time, so nothing is left of the request before.
  void Configure(const S3Request& request, const Target& target);
  // Sets the sizes of libcurl's buffers and the time limit. Large buffers make
  // TCP fast, but they are a waste for the many requests that have no body.
  void ConfigureSizes(const Payload& payload);

  // ---- The steps of Finish() ----

  // Fills in the error of the response, if there is one.
  void ExplainFailure(CURLcode result);
  // Turns the response into an error if the connection has another local
  // address than path_.source. That can mean another NIC, and then the reply
  // says nothing about the RDMA data, see route.h.
  void CheckLocalAddress();

  // ---- What libcurl calls ----

  // Returns what `callback` returns. No exception can pass through libcurl, so
  // this catches them and returns 0, and Finish() reports the failure.
  template <typename Callback>
  size_t Contain(const Callback& callback) noexcept;
  // Decides whether libcurl may send the request. It asks before the first
  // time, and does so again if a connection that worked before closes without
  // an answer. But by then the server can have done what the request asks for,
  // or it is still at it and uses the RDMA buffer. So the second time is
  // refused.
  static int OnSend(void* self, char* server_ip, char* local_ip,
                    int server_port, int local_port);
  // These two take a piece of the response. They return its size, or 0 to end
  // the transfer.
  static size_t OnHeader(char* data, size_t size, size_t count, void* self);
  static size_t OnBody(char* data, size_t size, size_t count, void* self);
  // Ends the transfer if it is cancelled. libcurl calls this about once a
  // second, and more often while data moves.
  static int OnProgress(void* self, curl_off_t download_total,
                        curl_off_t downloaded, curl_off_t upload_total,
                        curl_off_t uploaded);
  // Takes a copy of what libcurl sends.
  static int OnDebug(CURL* easy, curl_infotype type, char* data, size_t size,
                     void* self);
  // Adds a line of the head to the response.
  void AddHeader(const std::string& line);
  // Adds a piece of the body to the response, or to the memory for the payload.
  // Returns false if this is not what we asked for.
  bool AddBody(const char* data, size_t size);
  // Returns true if the request in flight has to end now.
  bool MustEnd();

  const S3Config* const config_;
  const Path& path_;  // A part of the configuration.
  // libcurl keeps pointers to these three, so they are above the handle.
  HeaderList connect_to_;
  HeaderList header_list_;
  char error_buffer_[CURL_ERROR_SIZE] = "";
  std::unique_ptr<CURL, EasyDeleter> easy_;
  Signer signer_;
  const CancelFlag* cancel_flag_ = nullptr;
  double deadline_ = std::numeric_limits<double>::infinity();

  // The request in flight, and what is known about it.
  const S3Request* request_ = nullptr;
  S3Response response_;
  double started_at_ = 0;
  // When it was first seen that it is cancelled, or 0.
  double cancelled_at_ = 0;
  // How often libcurl wanted to send it.
  int send_count_ = 0;
  bool callback_failed_ = false;

  double busy_seconds_ = 0;
};

}  // namespace verbs3

#endif  // VERBS3_S3_CONNECTION_H_
