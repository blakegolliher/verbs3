// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>

#include "engine.h"
#include "ops.h"
#include "protocol.h"
#include "range.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

namespace fs = std::filesystem;

namespace {

// Downloads one object, part by part, into a temporary file. Finish() refuses
// parts of another version. The Drain() that ends last, when to_write_ gets 0,
// gives the file its final name, and only that makes the download a success.
// Without it, the destructor removes the file.
class DownloadSource : public Source {
 public:
  DownloadSource(const S3Url& from, const ObjectInfo& object,
                 const fs::path& path, uint64_t part_size)
      : url_(from),
        object_(object),
        path_(path),
        tmp_(path.string() + StrFormat(".verbs3-%d", getpid())),
        part_size_(part_size),
        parts_(PartCount(object.size, part_size)),
        to_write_(parts_) {
    fd_ = OpenDirect(tmp_, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (object_.size == 0) {
      return;
    }
    // Returns the error, and doesn't set errno
    const int error = posix_fallocate(fd_, 0, static_cast<off_t>(object_.size));
    if (error) {
      close(fd_);
      unlink(tmp_.c_str());
      ThrowSystemError(error, "cannot reserve " + HumanBytes(object_.size) +
                                  " for " + path_.string());
    }
  }
  ~DownloadSource() override {
    close(fd_);
    if (!IsComplete()) {
      unlink(tmp_.c_str());
    }
  }

  bool Next(Task& t, char*) override {
    const uint64_t part = next_++;
    if (part >= parts_) {
      return false;
    }
    t.part = static_cast<uint32_t>(part);
    t.offset = part * part_size_;
    t.len = std::min(part_size_, object_.size - t.offset);
    t.transfer = Transfer::kDownload;
    t.req.method = "GET";
    t.req.bucket = url_.bucket;
    t.req.key = url_.key;
    if (parts_ > 1) {
      t.req.headers = RangeHeaders(RangeOf(t));
    }
    return true;
  }

  FinishAction Finish(Task& t, const S3Response& r, char*) override {
    std::string problem;
    if (parts_ > 1) {
      problem = RangeProblem(
          RangeOf(t), r, std::holds_alternative<RdmaTransfer>(t.req.payload));
    } else if (const std::string etag = r.Header("etag");
               !etag.empty() && !object_.etag.empty() && etag != object_.etag) {
      problem = "the object changed while it was being downloaded";
    }
    if (!problem.empty()) {
      throw Error("GET s3://" + url_.bucket + "/" + url_.key + ": " + problem);
    }
    return FinishAction::kDrain;
  }

  void Drain(Task& t, char* buf, S3Conn& control) override {
    // Whole blocks only; the surplus after the last byte is cut off below.
    const size_t padded = RoundUp(t.len, kDiskBlock);
    memset(buf + t.len, 0, padded - t.len);
    for (size_t put = 0; put < padded;) {
      // the object may be entirely in memory by now, with much left to write
      if (control.Cancelled()) {
        return;
      }
      const ssize_t n =
          pwrite(fd_, buf + put, std::min<uint64_t>(kDiskChunk, padded - put),
                 static_cast<off_t>(t.offset + put));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        ThrowSystemError(n < 0 ? errno : ENOSPC, "cannot write " + tmp_);
      }
      put += static_cast<size_t>(n);
    }
    if (--to_write_) {
      return;
    }
    if (ftruncate(fd_, static_cast<off_t>(object_.size)) || fsync(fd_)) {
      ThrowSystemError(errno, "cannot finish " + path_.string());
    }
    if (control.Cancelled()) {  // the last chance, and that took a while
      return;
    }
    if (rename(tmp_.c_str(), path_.c_str())) {
      ThrowSystemError(errno, "cannot finish " + path_.string());
    }
    published_ = true;
  }

  size_t files_done() const override { return published_ ? 1 : 0; }
  bool IsComplete() const override { return published_; }

 private:
  ObjectRange RangeOf(const Task& t) const {
    return {t.offset, t.len, object_.size, object_.etag};
  }

  const S3Url url_;
  const ObjectInfo object_;  // when the download started
  const fs::path path_;
  const std::string tmp_;
  const uint64_t part_size_;
  const uint32_t parts_;
  int fd_ = -1;
  std::atomic<uint64_t> next_{0};
  std::atomic<uint32_t> to_write_;      // parts
  std::atomic<bool> published_{false};  // the file has its final name
};

}  // namespace

int DownloadOne(const Options& opt, const S3Url& from,
                const std::string& path) {
  if (from.key.empty() || from.key.back() == '/') {
    throw Error("cp downloads one object, not a prefix");
  }
  const fs::path to = fs::is_directory(path)
                          ? path / fs::path(from.key).filename()
                          : fs::path(path);
  // It gets replaced, which would be the end of a pipe or of /dev/null
  if (fs::exists(to) && !fs::is_regular_file(to)) {
    throw Error(to.string() + " is not a regular file");
  }
  const Session s(opt);
  const double t0 = Now();
  const auto object = HeadObject(*ControlConnection(s), from.bucket, from.key);
  if (!object) {
    throw Error("no such object: s3://" + from.bucket + "/" + from.key);
  }
  const uint64_t part = ChoosePartSize(opt, object->size);
  if (object->size > part && !IdentifiesVersion(object->etag)) {
    throw Error(
        "the server gives no strong ETag for s3://" + from.bucket + "/" +
        from.key +
        ", so several requests could return parts of different versions of it" +
        (object->size <= kMaxTokenBytes
             ? ". Download it in one request, with --part-size " +
                   std::to_string(object->size)
             : ", and it is too large for one request"));
  }
  Totals t;
  Add(t, object->size, part);
  Engine engine(s.s3, EngineConfigFor(opt, s, t, part), s.rdma.get());
  PrintSetup(opt, s, engine, Now() - t0);

  DownloadSource source(from, *object, to, part);
  const Progress progress{"Downloading", object->size, 1};
  const RunStats st = RunTransfer(opt, s, engine, source, &progress);
  PrintResult("Downloaded", st, opt.transport, 1);
  return 0;
}

}  // namespace verbs3
