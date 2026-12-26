// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "support/fake_store.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "endpoint.h"
#include "file.h"
#include "protocol.h"
#include "s3_config.h"
#include "signing.h"
#include "support/fake_nic.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {
namespace {

constexpr char kHost[] = "127.0.0.1";
constexpr char kTokenHeader[] = "x-amz-rdma-token";
constexpr char kReplyHeader[] = "x-amz-rdma-reply";

std::string Decode(const std::string& text) {
  std::string decoded;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      decoded +=
          static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
      i += 2;
    } else {
      decoded += text[i];
    }
  }
  return decoded;
}

// Reads more into `buffer`. Returns false when the connection has ended.
bool Receive(int connection, std::string& buffer) {
  char chunk[65536];
  const ssize_t received = recv(connection, chunk, sizeof(chunk), 0);
  if (received <= 0) {
    return false;
  }
  buffer.append(chunk, static_cast<size_t>(received));
  return true;
}

// Returns false if the connection has ended.
bool Send(int connection, std::string_view data) {
  while (!data.empty()) {
    const ssize_t sent =
        send(connection, data.data(), data.size(), MSG_NOSIGNAL);
    if (sent <= 0) {
      return false;
    }
    data.remove_prefix(static_cast<size_t>(sent));
  }
  return true;
}

// Sends ten pieces, with this pause after each. Returns false if the connection
// has ended.
bool SendSlowly(int connection, std::string_view data,
                std::chrono::milliseconds pause) {
  constexpr size_t kPieces = 10;
  const size_t size = data.size() / kPieces + 1;
  while (!data.empty()) {
    if (!Send(connection, data.substr(0, size))) {
      return false;
    }
    data.remove_prefix(std::min(size, data.size()));
    std::this_thread::sleep_for(pause);
  }
  return true;
}

// Takes a target such as "/bucket/key?name=value" apart.
void ParseTarget(const std::string& target, StoreRequest& request) {
  const size_t mark = target.find('?');
  const std::string path = target.substr(0, mark);
  const size_t slash = path.find('/', 1);
  request.bucket =
      path.substr(1, slash == std::string::npos ? slash : slash - 1);
  if (slash != std::string::npos) {
    request.key = Decode(path.substr(slash + 1));
  }
  if (mark == std::string::npos) {
    return;
  }
  for (const std::string& parameter : Split(target.substr(mark + 1), '&')) {
    const size_t equals = parameter.find('=');
    request.query[Decode(parameter.substr(0, equals))] =
        equals == std::string::npos ? "" : Decode(parameter.substr(equals + 1));
  }
}

// Returns the next request, or nothing when the connection has ended. `buffer`
// keeps what belongs to the one after it.
std::optional<StoreRequest> ReadRequest(int connection, std::string& buffer) {
  constexpr std::string_view kHeadEnd = "\r\n\r\n";
  size_t head_size = buffer.find(kHeadEnd);
  while (head_size == std::string::npos) {
    if (!Receive(connection, buffer)) {
      return std::nullopt;
    }
    head_size = buffer.find(kHeadEnd);
  }
  std::istringstream head(buffer.substr(0, head_size));
  buffer.erase(0, head_size + kHeadEnd.size());

  StoreRequest request;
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

  const std::string stated_size = request.Header("content-length");
  const size_t size = stated_size.empty() ? 0 : std::stoul(stated_size);
  while (buffer.size() < size) {
    if (!Receive(connection, buffer)) {
      return std::nullopt;
    }
  }
  request.body = buffer.substr(0, size);
  buffer.erase(0, size);
  return request;
}

// Returns the reply in the form in which HTTP sends it.
std::string Serialize(const StoreReply& reply, bool with_body) {
  std::string text = "HTTP/1.1 " + std::to_string(reply.status) + " Fake\r\n";
  for (const auto& [name, value] : reply.headers) {
    text += name + ": " + value + "\r\n";
  }
  text += "Content-Length: " +
          reply.content_length.value_or(std::to_string(reply.body.size())) +
          "\r\n\r\n";
  return with_body ? text + reply.body : text;
}

// Returns a reply with an error code of S3.
StoreReply ErrorReply(int status, const std::string& code) {
  StoreReply reply = EmptyReply(status);
  reply.body = "<Error><Code>" + code + "</Code></Error>";
  return reply;
}

// Returns the reply to a method that S3 doesn't have for such a target.
StoreReply WrongMethod() { return ErrorReply(405, "MethodNotAllowed"); }

// Reduces the reply for a whole object to the range that was asked for.
StoreReply ReplyWithRange(const StoreReply& whole, const std::string& range) {
  constexpr std::string_view kUnit = "bytes=";
  std::optional<uint64_t> first;
  std::optional<uint64_t> last;
  const std::vector<std::string> ends = Split(range, '-');
  if (ends.size() == 2 && ends[0].starts_with(kUnit)) {
    first = ParseUint64(ends[0].substr(kUnit.size()));
    last = ParseUint64(ends[1]);
  }
  if (!first || !last || *first >= whole.body.size()) {
    return ErrorReply(416, "InvalidRange");
  }
  StoreReply reply = whole;
  reply.status = 206;
  reply.body = whole.body.substr(*first, *last - *first + 1);
  reply.headers["Content-Range"] =
      StrFormat("bytes %" PRIu64 "-%" PRIu64 "/%zu", *first,
                *first + reply.body.size() - 1, whole.body.size());
  return reply;
}

// Gives the socket a free port on the loopback interface. Returns the port.
// Throws Error.
int BindToFreePort(const FileDescriptor& socket) {
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof(address);
  auto* const generic = reinterpret_cast<sockaddr*>(&address);
  if (bind(socket.get(), generic, size) != 0 ||
      getsockname(socket.get(), generic, &size) != 0) {
    throw Error("can't get a loopback port");
  }
  return ntohs(address.sin_port);
}

// Returns a configuration for this port. `path_count` connections in a row use
// different paths.
S3Config ConfigFor(int port, size_t path_count) {
  Endpoint endpoint;
  endpoint.host = kHost;
  endpoint.port = port;
  endpoint.ips = {kHost};
  Path path;
  path.ip = kHost;
  S3Config config;
  config.endpoints = {endpoint};
  config.paths.assign(path_count, path);
  config.region = "us-east-1";
  config.access_key = "fake";
  config.secret_key = "fake";
  return config;
}

}  // namespace

std::string FakeEtag(const std::string& data) {
  return StrFormat("\"%016zx\"", std::hash<std::string>()(data));
}

StoreReply EmptyReply(int status) {
  StoreReply reply;
  reply.status = status;
  return reply;
}

std::string StoreRequest::Header(const std::string& name) const {
  const auto found = headers.find(name);
  return found == headers.end() ? "" : found->second;
}

// ---- The server -------------------------------------------------------------

FakeStore::FakeStore(FakeNic* nic, void (*on_thread_start)())
    : nic_(nic),
      on_thread_start_(on_thread_start),
      listener_(socket(AF_INET, SOCK_STREAM, 0)),
      port_(BindToFreePort(listener_)) {
  constexpr int kBacklog = 512;
  if (listen(listener_.get(), kBacklog) != 0) {
    throw Error("the fake store can't listen on its port");
  }
  acceptor_ = std::thread([this] {
    if (on_thread_start_ != nullptr) {
      on_thread_start_();
    }
    Accept();
  });
}

FakeStore::~FakeStore() {
  shutdown(listener_.get(), SHUT_RDWR);
  acceptor_.join();
  std::vector<std::thread> threads;
  {
    const std::lock_guard lock(mutex_);
    for (const FileDescriptor& connection : connections_) {
      if (connection.is_open()) {
        shutdown(connection.get(), SHUT_RDWR);
      }
    }
    threads.swap(threads_);
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
}

void FakeStore::Accept() {
  while (true) {
    sockaddr_in peer = {};
    socklen_t size = sizeof(peer);
    FileDescriptor connection(
        accept(listener_.get(), reinterpret_cast<sockaddr*>(&peer), &size));
    if (!connection.is_open()) {
      return;
    }
    char address[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &peer.sin_addr, address, sizeof(address));
    const std::string client = address;
    const int on = 1;
    setsockopt(connection.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

    const std::lock_guard lock(mutex_);
    connections_.push_back(std::move(connection));
    const size_t index = connections_.size() - 1;
    threads_.emplace_back([this, index, client] {
      if (on_thread_start_ != nullptr) {
        on_thread_start_();
      }
      Serve(index, client);
    });
  }
}

void FakeStore::Serve(size_t connection, const std::string& client) {
  int descriptor = -1;
  {
    const std::lock_guard lock(mutex_);
    descriptor = connections_[connection].get();
  }
  std::string buffer;
  bool can_go_on = true;
  while (can_go_on) {
    std::optional<StoreRequest> request = ReadRequest(descriptor, buffer);
    if (!request) {
      break;
    }
    request->client = client;
    can_go_on = ServeRequest(descriptor, *request, buffer);
  }
  const std::lock_guard lock(mutex_);
  connections_[connection].Close();
}

bool FakeStore::ServeRequest(int connection, StoreRequest& request,
                             std::string& buffer) {
  FaultPlan plan;
  {
    const std::lock_guard lock(mutex_);
    plan = plan_;
    log_.push_back(request);
    log_.back().body.clear();
  }
  const Fault fault = plan ? plan(request) : Fault();
  StoreReply reply;
  if (fault.apply) {
    reply = Handle(request, fault);
  }
  std::this_thread::sleep_for(fault.delay);
  const std::string text = Serialize(fault.reply.value_or(reply),
                                     /*with_body=*/request.method != "HEAD");
  const bool is_sent =
      fault.answer &&
      (fault.pause_between_pieces.count() == 0
           ? Send(connection, text)
           : SendSlowly(connection, text, fault.pause_between_pieces));
  ++answered_;
  if (is_sent && fault.closes_connection) {
    ReadRequest(connection, buffer);
  }
  return is_sent && !fault.closes_connection;
}

// ---- For tests --------------------------------------------------------------

S3Config FakeStore::Config(size_t path_count) const {
  return ConfigFor(port_, path_count);
}

void FakeStore::set_faults(FaultPlan plan) {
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
  return static_cast<size_t>(std::count_if(
      log_.begin(), log_.end(),
      [&](const StoreRequest& request) { return request.method == method; }));
}

// ---- What it does -----------------------------------------------------------

StoreReply FakeStore::Handle(StoreRequest& request, const Fault& fault) {
  bool has_moved = false;
  if (request.method == "PUT" && nic_ != nullptr) {
    if (const auto token = ParseToken(request.Header(kTokenHeader))) {
      request.body = nic_->Read(*token);
      if (request.body.size() != token->size) {
        // A failed RDMA READ is an error on the server, too.
        StoreReply reply = ErrorReply(500, "InternalError");
        reply.headers[kReplyHeader] = "500";
        return reply;
      }
      has_moved = true;
    }
  }

  const std::lock_guard lock(mutex_);
  StoreReply reply;
  if (request.bucket != "bucket") {
    reply = ErrorReply(404, "NoSuchBucket");
  } else if (request.Has("uploads") || request.Has("uploadId")) {
    reply = HandleUpload(request);
  } else if (request.key.empty()) {
    reply = HandleBucket(request);
  } else {
    reply = HandleObject(request, fault);
  }
  if (has_moved && reply.status == 200) {
    reply.headers[kReplyHeader] = "200";
  }
  return reply;
}

StoreReply FakeStore::HandleBucket(const StoreRequest& request) {
  StoreReply reply;
  if (request.method == "HEAD" && request.query.empty()) {
    return reply;
  }
  if (request.method != "GET") {
    return WrongMethod();
  }
  if (request.Has("versioning")) {
    reply.body = "<VersioningConfiguration>";
    if (!versioning_.empty()) {
      reply.body += "<Status>" + versioning_ + "</Status>";
    }
    reply.body += "</VersioningConfiguration>";
  } else if (request.Has("list-type")) {
    reply.body =
        "<ListBucketResult><IsTruncated>false</IsTruncated>"
        "<EncodingType>url</EncodingType>";
    const std::string prefix =
        request.Has("prefix") ? request.query.at("prefix") : "";
    for (const auto& [key, data] : objects_) {
      if (key.starts_with(prefix)) {
        reply.body += "<Contents><Key>" + UriEncodePath(key) +
                      "</Key><LastModified>2026-01-01T00:00:00.000Z"
                      "</LastModified><Size>" +
                      std::to_string(data.size()) + "</Size></Contents>";
      }
    }
    reply.body += "</ListBucketResult>";
  } else {
    // S3 would list the objects in an older format.
    return ErrorReply(501, "NotImplemented");
  }
  return reply;
}

StoreReply FakeStore::HandleUpload(StoreRequest& request) {
  StoreReply reply;
  if (request.Has("uploads")) {
    if (request.method != "POST") {
      return WrongMethod();
    }
    const std::string id = "upload-" + std::to_string(next_upload_++);
    uploads_[id].key = request.key;
    reply.body =
        "<InitiateMultipartUploadResult><Bucket>bucket</Bucket><UploadId>" +
        id + "</UploadId></InitiateMultipartUploadResult>";
    return reply;
  }
  const std::string id = request.query.at("uploadId");
  const auto upload = uploads_.find(id);
  if (upload == uploads_.end() || upload->second.key != request.key) {
    return ErrorReply(404, "NoSuchUpload");
  }
  if (request.method == "POST") {
    return CompleteUpload(id, request.body);
  }
  if (request.method == "DELETE") {
    uploads_.erase(id);
    reply.status = 204;
  } else if (request.method == "PUT") {
    const int part = std::stoi(request.query.at("partNumber"));
    reply.headers["ETag"] = FakeEtag(request.body);
    upload->second.parts[part] = std::move(request.body);
  } else if (request.method == "GET") {  // This is ListParts.
    reply.body = "<ListPartsResult/>";
  } else {
    return WrongMethod();
  }
  return reply;
}

StoreReply FakeStore::HandleObject(StoreRequest& request, const Fault& fault) {
  const bool has_versions = !versioning_.empty();
  StoreReply reply;
  if (request.method == "PUT") {
    reply.headers["ETag"] = FakeEtag(request.body);
    if (has_versions) {
      reply.headers["x-amz-version-id"] = "some-version";
    }
    objects_[request.key] = std::move(request.body);
    return reply;
  }
  if (request.method == "DELETE") {
    objects_.erase(request.key);
    reply.status = 204;
    if (has_versions && !request.Has("versionId")) {
      reply.headers["x-amz-delete-marker"] = "true";
    }
    return reply;
  }
  if (request.method != "GET" && request.method != "HEAD") {
    return WrongMethod();
  }
  return Get(request, fault);
}

// Serves GET and HEAD.
StoreReply FakeStore::Get(const StoreRequest& request, const Fault& fault) {
  const auto found = objects_.find(request.key);
  if (found == objects_.end()) {
    return ErrorReply(404, "NoSuchKey");
  }
  const std::string& data = found->second;
  const std::string etag = FakeEtag(data);
  const std::string wanted_etag = request.Header("if-match");
  if (!wanted_etag.empty() && wanted_etag != etag) {
    return ErrorReply(412, "PreconditionFailed");
  }
  StoreReply reply;
  reply.headers["ETag"] = etag;
  if (request.method == "HEAD") {
    reply.content_length = std::to_string(data.size());
    return reply;
  }
  reply.body = data;
  if (const std::string range = request.Header("range"); !range.empty()) {
    reply = ReplyWithRange(reply, range);
  }
  const auto token = ParseToken(request.Header(kTokenHeader));
  if (nic_ != nullptr && token && reply.status / 100 == 2) {
    // Like real servers, it reports success even if the RDMA WRITE failed.
    const uint64_t size = fault.rdma_bytes.value_or(reply.body.size());
    nic_->Write(*token, std::string_view(reply.body).substr(0, size));
    reply.headers[kReplyHeader] = std::to_string(reply.status);
    reply.headers["x-amz-rdma-bytes-transferred"] =
        std::to_string(reply.body.size());
    reply.body.clear();
  }
  return reply;
}

// Makes an object of the parts that the document lists. It must list all of
// them in order, because that is what verbs3 has to do. S3 would allow to leave
// some out.
StoreReply FakeStore::CompleteUpload(const std::string& id,
                                     const std::string& document) {
  const std::optional<XmlElement> list = ParseXml(document);
  if (!list || list->name != "CompleteMultipartUpload") {
    return ErrorReply(400, "MalformedXML");
  }
  const Upload& upload = uploads_.at(id);
  std::string data;
  size_t listed = 0;
  for (const auto& [number, part] : upload.parts) {
    if (listed == list->children.size() ||
        list->children[listed].TrimmedChildText("PartNumber") !=
            std::to_string(number) ||
        list->children[listed].RawChildText("ETag") != FakeEtag(part)) {
      return ErrorReply(400, "InvalidPart");
    }
    data += part;
    ++listed;
  }
  if (listed != list->children.size() || listed == 0) {
    return ErrorReply(400, "InvalidPart");
  }
  objects_[upload.key] = data;
  StoreReply reply;
  reply.body = "<CompleteMultipartUploadResult><Bucket>bucket</Bucket><Key>" +
               XmlEscape(upload.key) + "</Key><ETag>" + FakeEtag(data) +
               "</ETag></CompleteMultipartUploadResult>";
  uploads_.erase(id);
  return reply;
}

// ---- Nobody is there --------------------------------------------------------

ClosedPort::ClosedPort()
    : socket_(socket(AF_INET, SOCK_STREAM, 0)),
      port_(BindToFreePort(socket_)) {}

S3Config ClosedPort::Config() const {
  return ConfigFor(port_, /*path_count=*/1);
}

}  // namespace verbs3
