// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// A small object store on a loopback port, for tests that need no NIC and no
// server. It serves one bucket, keeps the objects in memory, records every
// request, and fails where a test tells it to. With a FakeNic it also moves
// payloads by "RDMA".
#ifndef VERBS3_TESTS_SUPPORT_FAKE_STORE_H_
#define VERBS3_TESTS_SUPPORT_FAKE_STORE_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "file.h"
#include "s3_config.h"
#include "support/fake_nic.h"
#include "util.h"

namespace verbs3 {

// What a client sent.
struct StoreRequest {
  std::string method;
  std::string bucket;
  // Without URL encoding. Empty if the request is for the bucket itself.
  std::string key;
  // Without URL encoding.
  StringMap query;
  // The names are in lower case.
  StringMap headers;
  // Empty in the log.
  std::string body;
  // The client's IPv4 address.
  std::string client;

  // Returns true if the query has such a parameter.
  bool Has(const std::string& name) const { return query.contains(name); }
  // Returns the value of the header, or an empty string.
  std::string Header(const std::string& name) const;
};

// What the store sends back.
struct StoreReply {
  int status = 200;
  StringMap headers;
  std::string body;
  // Sent as Content-Length instead of the size of the body.
  std::optional<std::string> content_length;
};

// Returns a reply with this status and nothing else.
StoreReply EmptyReply(int status);

// What happens to one request. By default nothing goes wrong.
struct Fault {
  // The store does what was asked.
  bool apply = true;
  // Without an answer, it closes the connection.
  bool answer = true;
  // Sent instead of the regular reply.
  std::optional<StoreReply> reply;
  // Before the reply.
  std::chrono::milliseconds delay{0};
  // If this isn't 0, the reply comes in ten pieces, with this pause after each.
  std::chrono::milliseconds pause_between_pieces{0};
  // Moves only this many bytes by RDMA, and reports a complete transfer.
  std::optional<uint64_t> rdma_bytes;
  // It closes the connection afterwards, but the client has already sent its
  // next request by then. That one gets no answer, and isn't in the log.
  bool closes_connection = false;
};

// Decides what happens to a request.
using FaultPlan = std::function<Fault(const StoreRequest&)>;

// The server runs from the constructor to the destructor. Any thread can call
// the functions.
class FakeStore {
 public:
  // Without `nic`, which must outlive this, it knows nothing about RDMA.
  // `on_thread_start` runs at the start of each of its threads, if there is
  // one. Throws Error.
  explicit FakeStore(FakeNic* nic = nullptr,
                     void (*on_thread_start)() = nullptr);
  FakeStore(const FakeStore&) = delete;
  FakeStore& operator=(const FakeStore&) = delete;
  ~FakeStore();

  // Returns what S3Connection and Engine need to use it. `path_count`
  // connections in a row use different paths.
  S3Config Config(size_t path_count = 1) const;
  int port() const { return port_; }

  // `plan` is called for every request, from the thread of its connection. That
  // can be at work on a request that the client has given up, even at the end
  // of a test. So all that `plan` refers to must be declared before the store.
  void set_faults(FaultPlan plan);

  // What it says about its bucket, also in its replies to PUT and DELETE. It
  // never really keeps old versions.
  void set_versioning(const std::string& status);

  std::map<std::string, std::string> objects() const;
  void Put(const std::string& key, const std::string& data);
  size_t open_uploads() const;
  std::vector<StoreRequest> log() const;
  // Returns how many requests with this method are in the log.
  size_t Count(const std::string& method) const;
  // Returns how many requests it is done with: the reply is sent, or there will
  // be none.
  size_t answered() const { return answered_; }

 private:
  // A multipart upload that isn't complete yet.
  struct Upload {
    std::string key;
    // By part number.
    std::map<int, std::string> parts;
  };

  // Waits for connections, and starts a thread for each.
  void Accept();
  // Serves the requests of the connection with this index until it ends.
  void Serve(size_t connection, const std::string& client);
  // Serves one request. Returns true if the connection can go on.
  bool ServeRequest(int connection, StoreRequest& request, std::string& buffer);

  // These return the regular reply. All but the first need the mutex.
  StoreReply Handle(StoreRequest& request, const Fault& fault);
  StoreReply HandleBucket(const StoreRequest& request);
  StoreReply HandleUpload(StoreRequest& request);
  StoreReply HandleObject(StoreRequest& request, const Fault& fault);
  StoreReply Get(const StoreRequest& request, const Fault& fault);
  StoreReply CompleteUpload(const std::string& id, const std::string& document);

  FakeNic* const nic_;
  void (*const on_thread_start_)();
  FileDescriptor listener_;
  const int port_;
  std::atomic<size_t> answered_{0};
  std::thread acceptor_;

  // Guards everything below.
  mutable std::mutex mutex_;
  std::vector<std::thread> threads_;
  // Those that have ended are closed.
  std::vector<FileDescriptor> connections_;
  FaultPlan plan_;
  std::map<std::string, std::string> objects_;
  // By upload ID.
  std::map<std::string, Upload> uploads_;
  int next_upload_ = 1;
  // Empty if it was never enabled.
  std::string versioning_;
  std::vector<StoreRequest> log_;
};

// Returns the ETag of an object with this data, with the quotes.
std::string FakeEtag(const std::string& data);

// A port on which nobody listens while this exists. That of a store which was
// destroyed could belong to a store of another test at once.
class ClosedPort {
 public:
  // Throws Error.
  ClosedPort();
  ClosedPort(const ClosedPort&) = delete;
  ClosedPort& operator=(const ClosedPort&) = delete;

  // Returns what S3Connection and Engine need to try it.
  S3Config Config() const;

 private:
  const FileDescriptor socket_;
  const int port_;
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_STORE_H_
