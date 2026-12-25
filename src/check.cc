// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 check: prove that object data really moves over RDMA, in both
// directions.
#include "check.h"

#include <cstdio>
#include <cstring>
#include <memory>

#include "buffer.h"
#include "cancel.h"
#include "commands.h"
#include "counters.h"
#include "ops.h"
#include "protocol.h"
#include "scratch.h"
#include "session.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

namespace {

constexpr size_t kSize = 1024 * 1024;
constexpr char kKeyStart[] = "verbs3-check-";  // after the user's prefix
constexpr unsigned char kPattern = 0xA5;
constexpr double kDeleteSeconds = 30;

size_t FirstDifference(const unsigned char* a, const unsigned char* b,
                       size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) {
      return i;
    }
  }
  return n;
}

// Empty if both are equal
std::string Compare(const unsigned char* got, const unsigned char* want) {
  const size_t at = FirstDifference(got, want, kSize);
  if (at == kSize) {
    return "";
  }
  size_t untouched = 0;
  for (size_t i = 0; i < kSize; i++) {
    if (got[i] == kPattern) {
      untouched++;
    }
  }
  if (untouched == kSize) {
    return "NO DATA ARRIVED: the server reported success but never wrote to "
           "our buffer. Check that client and server use the same RoCE MTU.";
  }
  return StrFormat("data differs from byte %zu on", at);
}

class PathCheck {
 public:
  PathCheck(const CheckTarget& t, size_t path)
      : target_(t), conn_(t.s3, path), nics_{t.nics.at(conn_.path().nic)} {
    conn_.CancelOn(&interrupted);
    uint64_t id;
    FillRandom(&id, sizeof id);
    key_ = target_.parent.key + kKeyStart +
           StrFormat("%016llx", static_cast<unsigned long long>(id));
    FillRandom(data_.data(), kSize);
  }

  CheckResult Run() {
    try {
      if (UploadByRdma()) {
        DownloadByRdma();
      }
      if (stored_) {
        DownloadByHttp();
      }
    } catch (...) {
      DeleteTestObject();
      throw;
    }
    steps_.object_left = !DeleteTestObject();
    return steps_;
  }

 private:
  bool UploadByRdma() {
    auto buffer = std::make_unique<TransferBuffer>(kHugePage, &target_.rdma);
    memcpy(buffer->data(), data_.data(), kSize);
    const std::vector<PortCounters> before = ReadCounters(nics_, target_.sysfs);
    maybe_stored_ = unanswered_ = true;  // for now
    const bool ok = MoveByRdma("PUT", buffer);
    if (ok) {
      CheckCounters("NIC counters for the PUT", true, before);
    }
    if (!stored_) {
      return false;
    }
    // A server that ignored the token has stored an empty object, so ask for
    // the size.
    const S3Response r = Send("HEAD", NoPayload{});
    const std::string length = r.Header("content-length");
    Result(r.HttpSucceeded() && length == std::to_string(kSize),
           "HEAD shows the full size",
           r.HttpSucceeded() ? length + " bytes" : r.ErrorText());
    return ok;
  }

  void DownloadByRdma() {
    auto buffer = std::make_unique<TransferBuffer>(kHugePage, &target_.rdma);
    memset(buffer->data(), kPattern, kSize);
    const std::vector<PortCounters> before = ReadCounters(nics_, target_.sysfs);
    if (!MoveByRdma("GET", buffer)) {
      return;
    }
    CheckCounters("NIC counters for the GET", false, before);
    if (!ResultOfComparison(
            "RDMA download matches",
            reinterpret_cast<const unsigned char*>(buffer->data()))) {
      // the data may still be on its way
      TransferBuffer::Retire(std::move(buffer));
    }
  }

  // The independent check of what the server stored
  void DownloadByHttp() {
    std::vector<unsigned char> buffer(kSize, kPattern);
    const HttpDownload payload{buffer.data(), kSize};
    const S3Response r = Send("GET", payload);
    const std::string problem = PayloadProblem(MakeRequest("GET", payload), r);
    if (problem.empty()) {
      ResultOfComparison("Plain HTTP download matches", buffer.data());
    } else {
      Result(false, "Plain HTTP download matches", problem);
    }
  }

  // Retires the buffer unless the request succeeded, because the server may
  // still use it then.
  bool MoveByRdma(const std::string& method,
                  std::unique_ptr<TransferBuffer>& buffer) {
    const RdmaTransfer payload{buffer->Token(kSize, conn_.path().nic), kSize};
    ShowToken(payload.token, method == "PUT");
    std::string problem;
    try {
      const S3Response r = Send(method, payload);
      problem = PayloadProblem(MakeRequest(method, payload), r);
      if (method == "PUT") {
        unanswered_ = Classify(r) == Answer::kUnclear;
        stored_ = r.HttpSucceeded();
        version_ = CreatedVersion(r);
      }
    } catch (...) {
      TransferBuffer::Retire(std::move(buffer));
      throw;
    }
    if (!problem.empty()) {
      TransferBuffer::Retire(std::move(buffer));
    }
    Result(problem.empty(), method + " 1 MiB over RDMA", problem);
    return problem.empty();
  }

  S3Request MakeRequest(const std::string& method,
                        const Payload& payload) const {
    S3Request r;
    r.method = method;
    r.bucket = target_.parent.bucket;
    r.key = key_;
    r.payload = payload;
    return r;
  }

  S3Response Send(const std::string& method, const Payload& payload) {
    const S3Request req = MakeRequest(method, payload);
    S3Response r = conn_.Run(req);
    // The server can close the connection right when a request goes out. Asking
    // again does no harm if RDMA isn't involved.
    if (Classify(r) == Answer::kUnclear && !conn_.Cancelled() &&
        !std::holds_alternative<RdmaTransfer>(payload)) {
      r = conn_.Run(req);
    }
    if (target_.verbose > 1) {
      printf("\n%s%s%s\n", r.request_head.c_str(), r.response_head.c_str(),
             r.body.c_str());
    } else if (target_.verbose) {
      printf(
          "        %s %s: HTTP %ld from %s in %.2f ms, x-amz-rdma-reply='%s', "
          "x-amz-rdma-bytes-transferred='%s'\n",
          method.c_str(), key_.c_str(), r.status, r.server_ip.c_str(),
          r.seconds * 1000, r.Header("x-amz-rdma-reply").c_str(),
          r.Header("x-amz-rdma-bytes-transferred").c_str());
    }
    if (conn_.Cancelled() && !r.HttpSucceeded()) {
      throw Interrupted();
    }
    return r;
  }

  // False if the object is still there
  bool DeleteTestObject() noexcept {
    if (!maybe_stored_) {
      return true;
    }
    std::string problem;
    try {
      S3Conn c(target_.s3, 0);  // another one, which goes on after Ctrl-C
      c.CancelAt(Now() + kDeleteSeconds);
      problem = DeleteObject(c, target_.parent.bucket, key_, version_);
      if (unanswered_) {
        c.Pause(kLateUpload);
        problem = DeleteObject(c, target_.parent.bucket, key_, version_);
      }
    } catch (const std::exception& e) {
      problem = e.what();
    }
    if (!problem.empty()) {
      printf("  note  could not delete the test object s3://%s/%s: %s\n",
             target_.parent.bucket.c_str(), key_.c_str(), problem.c_str());
    }
    return problem.empty();
  }

  void Result(bool ok, const std::string& what, const std::string& detail) {
    Print(ok ? "PASS" : "FAIL", what, detail);
    if (!ok) {
      steps_.failed++;
    }
  }

  static void Print(const char* verdict, const std::string& what,
                    const std::string& detail) {
    printf("  %-4s  %-34s %s\n", verdict, what.c_str(), detail.c_str());
    fflush(stdout);
  }

  bool ResultOfComparison(const std::string& what, const unsigned char* got) {
    const std::string difference = Compare(got, data_.data());
    Result(difference.empty(), what,
           difference.empty() ? "all bytes identical" : difference);
    return difference.empty();
  }

  void ShowToken(const std::string& token, bool put) const {
    TokenInfo t;
    if (!target_.verbose) {
      return;
    }
    if (DecodeToken(token, t)) {
      printf(
          "        token: address 0x%llx, length %llu, rkey 0x%x, LID %u, DCT "
          "number 0x%x, GID %s\n",
          static_cast<unsigned long long>(t.addr),
          static_cast<unsigned long long>(t.size), t.rkey, t.lid, t.dctn,
          t.gid.c_str());
    } else {
      printf("        token (not in the documented format): %s\n",
             token.c_str());
    }
    printf(
        "        the server is expected to issue RDMA %s (inferred from the "
        "protocol)\n",
        put ? "READ, pulling from our buffer"
            : "WRITE, pushing into our buffer");
  }

  // Did the NIC move about kSize bytes in the direction that this operation
  // needs?
  void CheckCounters(const char* what, bool put,
                     const std::vector<PortCounters>& before) {
    const std::vector<PortChanges> changes =
        ChangesBetween(before, ReadCounters(nics_, target_.sysfs));
    const auto increase = [&](const char* name) {
      const auto& by = changes.at(0).by;  // of the only NIC
      const auto found = by.find(name);
      return found == by.end() ? std::nullopt : found->second;
    };
    // When the server is on this very NIC (local tests), all data counts as
    // received only.
    const char* moved = put && conn_.path().ip != nics_[0].ipv4
                            ? "port_xmit_data"
                            : "port_rcv_data";
    const char* operations = put ? "rx_read_requests" : "rx_write_requests";
    const std::optional<uint64_t> bytes = increase(moved);
    const std::optional<uint64_t> count = increase(operations);
    if (!bytes || !count) {
      Print("n/a", what,
            std::string("this NIC doesn't tell: ") +
                (bytes ? operations : moved));
      steps_.unknown++;
      return;
    }
    Result(
        *bytes >= kSize && *count > 0, what,
        StrFormat("%s +%s, %s +%llu%s", moved, HumanBytes(*bytes).c_str(),
                  operations, static_cast<unsigned long long>(*count),
                  *bytes > 2 * kSize ? "  (includes other traffic on this port)"
                                     : ""));
  }

  const CheckTarget& target_;
  S3Conn conn_;
  const std::vector<Nic> nics_;  // only the one that this path uses
  std::string key_;
  std::vector<unsigned char> data_ = std::vector<unsigned char>(kSize);
  bool maybe_stored_ = false;  // an upload was sent
  bool unanswered_ = false;    // and there was never an answer to it
  bool stored_ = false;        // the server says so
  std::string version_;
  CheckResult steps_;
};

}  // namespace

CheckResult CheckPath(const CheckTarget& target, size_t path) {
  return PathCheck(target, path).Run();
}

int RunCheck(const Options& opt) {
  const S3Url url = ParseS3Prefix(opt.args[0]);
  const Session session(opt);
  fputs(session.About().c_str(), stdout);
  RequireUnversionedBucket(*ControlConnection(session), url.bucket,
                           url.key + kKeyStart);

  const CheckTarget target{session.s3, session.nics, *session.rdma,
                           url,        opt.verbose,  opt.sysfs};
  size_t bad = 0, unconfirmed = 0, left = 0;
  const size_t n = session.s3.paths.size();
  for (size_t i = 0; i < n; i++) {
    ThrowIfInterrupted();
    const Path& p = session.s3.paths[i];
    const Endpoint& e = session.s3.endpoints[p.endpoint];
    printf("\nPath %zu of %zu: %s://%s at %s, through %s\n", i + 1, n,
           e.tls ? "https" : "http", e.Authority().c_str(), p.ip.c_str(),
           session.nics[p.nic].ibdev.c_str());
    const CheckResult steps = CheckPath(target, i);
    if (steps.failed > 0) {
      bad++;
    }
    if (steps.unknown > 0) {
      unconfirmed++;
    }
    if (steps.object_left) {
      left++;
    }
  }
  if (bad) {
    printf("\nRDMA is NOT working%s.\n",
           bad == n ? "" : StrFormat(" on %zu of %zu paths", bad, n).c_str());
  } else {
    printf("\nRDMA works in both directions%s.%s\n",
           n == 1 ? "" : StrFormat(" on all %zu paths", n).c_str(),
           unconfirmed ? " All data arrived, but there are no NIC counters "
                         "that confirm how."
                       : "");
  }
  if (left) {
    printf("%zu test object%s could not be deleted, see above.\n", left,
           left == 1 ? "" : "s");
  }
  return bad || left ? 1 : 0;
}

}  // namespace verbs3
