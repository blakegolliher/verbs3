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
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "s3.h"
#include "support/fake_nic.h"

namespace verbs3 {

struct StoreRequest {
  std::string method;
  std::string key;     // decoded; empty if the request is for the bucket itself
  StringMap query;     // decoded
  StringMap headers;   // lower-case names
  std::string body;    // cleared in the log
  std::string client;  // its IPv4 address
  bool Has(const std::string& name) const { return query.count(name) > 0; }
};

struct StoreReply {
  int status = 200;
  StringMap headers;
  std::string body;
  // Sent as Content-Length instead of the size of the body
  std::optional<std::string> content_length;
};

// What happens to one request. By default nothing goes wrong.
struct Fault {
  bool apply = true;                // the store does what was asked
  bool answer = true;               // false: it closes the connection instead
  std::optional<StoreReply> reply;  // sent instead of the regular reply
  std::chrono::milliseconds delay{0};  // before the reply
  // Moves only this many bytes by RDMA, and reports a complete transfer
  std::optional<uint64_t> rdma_bytes;
  // It closes the connection afterwards, but the client has already sent its
  // next request by then. That one gets no answer, and isn't in the log.
  bool last = false;
};

class FakeStore {
 public:
  explicit FakeStore(FakeNic* nic = nullptr);
  ~FakeStore();
  FakeStore(const FakeStore&) = delete;
  FakeStore& operator=(const FakeStore&) = delete;

  // Called at the start of each thread of the store, if set
  static inline void (*on_thread_start)() = nullptr;

  // For S3Conn and Engine. `paths` connections in a row use different paths.
  S3Config Config(size_t paths = 1) const;
  int port() const { return port_; }

  // Called for every request, from the thread of its connection. That can be at
  // work on a request that the client has given up, even at the end of a test.
  // Then all that `plan` refers to must be declared before the store.
  void set_faults(std::function<Fault(const StoreRequest&)> plan);

  // What it says about its bucket, also in its replies to PUT and DELETE. It
  // never really keeps old versions.
  void set_versioning(const std::string& status);

  std::map<std::string, std::string> objects() const;
  void Put(const std::string& key, const std::string& data);
  size_t open_uploads() const;
  std::vector<StoreRequest> log() const;
  size_t Count(const std::string& method) const;  // in the log
  // Requests that it is done with: the reply is sent, or there will be none
  size_t answered() const { return answered_; }

 private:
  struct Upload {
    std::string key;
    std::map<int, std::string> parts;
  };

  void Accept();
  void Serve(int connection, const std::string& client);
  StoreReply Handle(StoreRequest& request, const Fault& fault);
  StoreReply Get(const StoreRequest& request, const Fault& fault);
  StoreReply List(const StoreRequest& request);
  StoreReply Complete(const StoreRequest& request);

  FakeNic* const nic_;
  int listener_ = -1;
  int port_ = 0;
  std::atomic<size_t> answered_{0};
  std::thread acceptor_;

  mutable std::mutex mutex_;  // guards everything below
  std::vector<std::thread> threads_;
  std::vector<int> connections_;  // -1: closed
  std::function<Fault(const StoreRequest&)> plan_;
  std::map<std::string, std::string> objects_;
  std::map<std::string, Upload> uploads_;  // by upload ID
  int next_upload_ = 1;
  std::string versioning_;  // empty: never enabled
  std::vector<StoreRequest> log_;
};

std::string FakeEtag(const std::string& data);  // with the quotes

}  // namespace verbs3

#endif  // VERBS3_TESTS_SUPPORT_FAKE_STORE_H_
