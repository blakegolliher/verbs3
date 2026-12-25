// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_store.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <sstream>

#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

std::string Decode(const std::string& text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      out += text[i];
    }
  }
  return out;
}

// Reads more into `buffer`. False when the connection has ended.
bool Receive(int connection, std::string& buffer) {
  char chunk[65536];
  const ssize_t received = recv(connection, chunk, sizeof(chunk), 0);
  if (received <= 0) {
    return false;
  }
  buffer.append(chunk, static_cast<size_t>(received));
  return true;
}

bool Send(int connection, const std::string& data) {
  for (size_t sent = 0; sent < data.size();) {
    const ssize_t n =
        send(connection, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

// "/bucket/key?name=value" into key and query
void ParseTarget(const std::string& target, StoreRequest& request) {
  const size_t mark = target.find('?');
  const std::string path = target.substr(0, mark);
  const size_t slash = path.find('/', 1);
  if (slash != std::string::npos) {
    request.key = Decode(path.substr(slash + 1));
  }
  if (mark == std::string::npos) {
    return;
  }
  std::istringstream list(target.substr(mark + 1));
  for (std::string item; std::getline(list, item, '&');) {
    const size_t equals = item.find('=');
    request.query[Decode(item.substr(0, equals))] =
        equals == std::string::npos ? "" : Decode(item.substr(equals + 1));
  }
}

// Reads one request. `buffer` keeps what belongs to the next one.
bool ReadRequest(int connection, std::string& buffer, StoreRequest& request) {
  size_t end = 0;
  while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
    if (!Receive(connection, buffer)) {
      return false;
    }
  }
  std::istringstream head(buffer.substr(0, end));
  buffer.erase(0, end + 4);
  std::string target;
  std::string line;
  head >> request.method >> target;
  std::getline(head, line);
  while (std::getline(head, line)) {
    const size_t colon = line.find(':');
    request.headers[ToLower(line.substr(0, colon))] =
        Trim(line.substr(colon + 1));
  }
  ParseTarget(target, request);
  const auto length = request.headers.find("content-length");
  const size_t size =
      length == request.headers.end() ? 0 : std::stoul(length->second);
  while (buffer.size() < size) {
    if (!Receive(connection, buffer)) {
      return false;
    }
  }
  request.body = buffer.substr(0, size);
  buffer.erase(0, size);
  return true;
}

std::string Serialize(const StoreReply& reply, bool head_only) {
  std::string text = "HTTP/1.1 " + std::to_string(reply.status) + " Fake\r\n";
  for (const auto& [name, value] : reply.headers) {
    text += name + ": " + value + "\r\n";
  }
  text += "Content-Length: " +
          reply.content_length.value_or(std::to_string(reply.body.size())) +
          "\r\n\r\n";
  return head_only ? text : text + reply.body;
}

StoreReply ErrorReply(int status, const std::string& code) {
  return {status, {}, "<Error><Code>" + code + "</Code></Error>", {}};
}

}  // namespace

std::string FakeEtag(const std::string& data) {
  return StrFormat("\"%016zx\"", std::hash<std::string>()(data));
}

FakeStore::FakeStore(FakeNic* nic) : nic_(nic) {
  listener_ = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  auto* generic = reinterpret_cast<sockaddr*>(&address);
  if (bind(listener_, generic, size) != 0 || listen(listener_, 512) != 0 ||
      getsockname(listener_, generic, &size) != 0) {
    throw Error("the fake store can't listen on a loopback port");
  }
  port_ = ntohs(address.sin_port);
  acceptor_ = std::thread([this] {
    if (on_thread_start != nullptr) {
      on_thread_start();
    }
    Accept();
  });
}

FakeStore::~FakeStore() {
  shutdown(listener_, SHUT_RDWR);
  acceptor_.join();
  close(listener_);
  std::vector<std::thread> threads;
  {
    const std::lock_guard lock(mutex_);
    for (const int connection : connections_) {
      if (connection >= 0) {
        shutdown(connection, SHUT_RDWR);
      }
    }
    threads.swap(threads_);
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

S3Config FakeStore::Config(size_t paths) const {
  S3Config config;
  config.endpoints = {{false, "127.0.0.1", port_, {"127.0.0.1"}}};
  config.paths.assign(paths, Path{0, "127.0.0.1"});
  config.region = "us-east-1";
  config.access_key = "fake";
  config.secret_key = "fake";
  return config;
}

void FakeStore::set_faults(std::function<Fault(const StoreRequest&)> plan) {
  const std::lock_guard lock(mutex_);
  plan_ = std::move(plan);
}

void FakeStore::set_versioning(const std::string& status) {
  const std::lock_guard lock(mutex_);
  versioning_ = status;
}

std::map<std::string, std::string> FakeStore::objects() const {
  const std::lock_guard lock(mutex_);
  return objects_;
}

void FakeStore::Put(const std::string& key, const std::string& data) {
  const std::lock_guard lock(mutex_);
  objects_[key] = data;
}

size_t FakeStore::open_uploads() const {
  const std::lock_guard lock(mutex_);
  return uploads_.size();
}

std::vector<StoreRequest> FakeStore::log() const {
  const std::lock_guard lock(mutex_);
  return log_;
}

size_t FakeStore::Count(const std::string& method) const {
  const std::lock_guard lock(mutex_);
  size_t count = 0;
  for (const StoreRequest& request : log_) {
    count += request.method == method;
  }
  return count;
}

void FakeStore::Accept() {
  for (;;) {
    sockaddr_in peer{};
    socklen_t size = sizeof(peer);
    const int connection =
        accept(listener_, reinterpret_cast<sockaddr*>(&peer), &size);
    if (connection < 0) {
      return;
    }
    char client[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &peer.sin_addr, client, sizeof(client));
    const int on = 1;
    setsockopt(connection, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    const std::lock_guard lock(mutex_);
    connections_.push_back(connection);
    threads_.emplace_back([this, connection, client = std::string(client)] {
      if (on_thread_start != nullptr) {
        on_thread_start();
      }
      Serve(connection, client);
    });
  }
}

void FakeStore::Serve(int connection, const std::string& client) {
  std::string buffer;
  for (;;) {
    StoreRequest request;
    if (!ReadRequest(connection, buffer, request)) {
      break;
    }
    request.client = client;
    std::function<Fault(const StoreRequest&)> plan;
    {
      const std::lock_guard lock(mutex_);
      plan = plan_;
      log_.push_back(request);
      log_.back().body.clear();
    }
    const Fault fault = plan ? plan(request) : Fault{};
    StoreReply reply;
    if (fault.apply) {
      reply = Handle(request, fault);
    }
    std::this_thread::sleep_for(fault.delay);
    const bool sent =
        fault.answer && Send(connection, Serialize(fault.reply.value_or(reply),
                                                   request.method == "HEAD"));
    ++answered_;
    if (!sent) {
      break;
    }
    if (fault.last) {
      ReadRequest(connection, buffer, request);
      break;
    }
  }
  const std::lock_guard lock(mutex_);
  for (int& known : connections_) {
    if (known == connection) {
      known = -1;
    }
  }
  close(connection);
}

StoreReply FakeStore::Handle(StoreRequest& request, const Fault& fault) {
  StoreReply reply;
  const auto token = request.headers.find("x-amz-rdma-token");
  TokenInfo info;
  if (request.method == "PUT" && nic_ && token != request.headers.end() &&
      DecodeToken(token->second, info)) {
    request.body = nic_->Read(info);
    if (request.body.size() != info.size) {
      // A failed RDMA READ is an error on the server too.
      reply = ErrorReply(500, "InternalError");
      reply.headers["x-amz-rdma-reply"] = "500";
      return reply;
    }
    reply.headers["x-amz-rdma-reply"] = "200";
  }

  const std::lock_guard lock(mutex_);
  if (request.method == "GET" && request.Has("list-type")) {
    return List(request);
  }
  if (request.method == "GET" && request.Has("versioning")) {
    reply.body = "<VersioningConfiguration>";
    if (!versioning_.empty()) {
      reply.body += "<Status>" + versioning_ + "</Status>";
    }
    reply.body += "</VersioningConfiguration>";
    return reply;
  }
  if (request.method == "POST" && request.Has("uploads")) {
    const std::string id = "upload-" + std::to_string(next_upload_++);
    uploads_[id].key = request.key;
    reply.body =
        "<InitiateMultipartUploadResult><Bucket>bucket</Bucket><UploadId>" +
        id + "</UploadId></InitiateMultipartUploadResult>";
    return reply;
  }
  if (request.Has("uploadId")) {
    const auto upload = uploads_.find(request.query["uploadId"]);
    if (upload == uploads_.end()) {
      return ErrorReply(404, "NoSuchUpload");
    }
    if (request.method == "POST") {
      return Complete(request);
    }
    if (request.method == "DELETE") {
      uploads_.erase(upload);
      reply.status = 204;
    } else if (request.method == "PUT") {
      const int part = std::stoi(request.query["partNumber"]);
      reply.headers["ETag"] = FakeEtag(request.body);
      upload->second.parts[part] = std::move(request.body);
    }
    return reply;
  }
  if (request.method == "PUT") {
    reply.headers["ETag"] = FakeEtag(request.body);
    objects_[request.key] = std::move(request.body);
    if (!versioning_.empty()) {
      reply.headers["x-amz-version-id"] = "some-version";
    }
  } else if (request.method == "DELETE") {
    objects_.erase(request.key);
    reply.status = 204;
    if (!versioning_.empty() && !request.Has("versionId")) {
      reply.headers["x-amz-delete-marker"] = "true";
    }
  } else if (!request.key.empty()) {
    return Get(request, fault);
  }
  return reply;
}

// GET and HEAD of an object. Runs under the mutex.
StoreReply FakeStore::Get(const StoreRequest& request, const Fault& fault) {
  const auto found = objects_.find(request.key);
  if (found == objects_.end()) {
    return ErrorReply(404, "NoSuchKey");
  }
  const std::string& data = found->second;
  StoreReply reply;
  reply.headers["ETag"] = FakeEtag(data);
  if (const auto match = request.headers.find("if-match");
      match != request.headers.end() && match->second != FakeEtag(data)) {
    return ErrorReply(412, "PreconditionFailed");
  }
  if (request.method == "HEAD") {
    reply.content_length = std::to_string(data.size());
    return reply;
  }
  reply.body = data;
  if (const auto range = request.headers.find("range");
      range != request.headers.end()) {
    unsigned long long first = 0;
    unsigned long long last = 0;
    if (sscanf(range->second.c_str(), "bytes=%llu-%llu", &first, &last) != 2 ||
        first >= data.size()) {
      return ErrorReply(416, "InvalidRange");
    }
    reply.status = 206;
    reply.body = data.substr(first, last - first + 1);
    reply.headers["Content-Range"] =
        StrFormat("bytes %llu-%llu/%zu", first, first + reply.body.size() - 1,
                  data.size());
  }
  const auto token = request.headers.find("x-amz-rdma-token");
  TokenInfo info;
  if (nic_ && token != request.headers.end() &&
      DecodeToken(token->second, info)) {
    // Like real servers, it reports success even if the RDMA WRITE failed.
    const uint64_t size = fault.rdma_bytes.value_or(reply.body.size());
    nic_->Write(info, std::string_view(reply.body).substr(0, size));
    reply.headers["x-amz-rdma-reply"] = std::to_string(reply.status);
    reply.headers["x-amz-rdma-bytes-transferred"] =
        std::to_string(reply.body.size());
    reply.body.clear();
  }
  return reply;
}

StoreReply FakeStore::List(const StoreRequest& request) {
  StoreReply reply;
  reply.body =
      "<ListBucketResult><IsTruncated>false</IsTruncated>"
      "<EncodingType>url</EncodingType>";
  const std::string prefix =
      request.Has("prefix") ? request.query.at("prefix") : "";
  for (const auto& [key, data] : objects_) {
    if (key.starts_with(prefix)) {
      reply.body += "<Contents><Key>" + UriEncode(key, true) +
                    "</Key><LastModified>2026-01-01T00:00:00.000Z"
                    "</LastModified><Size>" +
                    std::to_string(data.size()) + "</Size></Contents>";
    }
  }
  reply.body += "</ListBucketResult>";
  return reply;
}

StoreReply FakeStore::Complete(const StoreRequest& request) {
  const auto upload = uploads_.find(request.query.at("uploadId"));
  std::string data;
  for (const auto& [number, part] : upload->second.parts) {
    data += part;
  }
  objects_[upload->second.key] = data;
  StoreReply reply;
  reply.body = "<CompleteMultipartUploadResult><Bucket>bucket</Bucket><Key>" +
               XmlEscape(upload->second.key) + "</Key><ETag>" + FakeEtag(data) +
               "</ETag></CompleteMultipartUploadResult>";
  uploads_.erase(upload);
  return reply;
}

}  // namespace verbs3
