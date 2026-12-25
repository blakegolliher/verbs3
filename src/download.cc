// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>

#include "engine.h"
#include "file.h"
#include "ops.h"
#include "protocol.h"
#include "range.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

namespace {

// Downloads one object, part by part, into a temporary file. Finish() refuses
// parts of another version. The Drain() that ends last, when to_write_ gets 0,
// gives the file its final name, and only that makes the download a success.
// Without it, the destructor removes the file.
class DownloadSource : public Source {
 public:
  DownloadSource(const S3Url& from, const ObjectInfo& object,
                 const std::string& path, uint64_t part_size)
      : url_(from),
        object_(object),
        path_(path),
        tmp_(path + StrFormat(".verbs3-%d", getpid())),
        part_size_(part_size),
        parts_(PartCount(object.size, part_size)),
        to_write_(parts_) {
    file_ = OpenAt(AT_FDCWD, tmp_, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (!file_.is_open()) {
      ThrowSystemError(errno, "cannot open " + tmp_);
    }
    try {
      UseDirectIo(file_, tmp_);
      Reserve();
    } catch (const Error&) {
      unlink(tmp_.c_str());
      throw;
    }
  }
  ~DownloadSource() override {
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
    const Transport transport =
        std::holds_alternative<RdmaTransfer>(t.req.payload) ? Transport::kRdma
                                                            : Transport::kTcp;
    const std::string problem = parts_ > 1
                                    ? RangeProblem(RangeOf(t), r, transport)
                                    : WholeProblem(object_, r, transport);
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
      const ssize_t n = pwrite(file_.get(), buf + put,
                               std::min<uint64_t>(kDiskChunk, padded - put),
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
    if (ftruncate(file_.get(), static_cast<off_t>(object_.size)) ||
        fsync(file_.get())) {
      ThrowSystemError(errno, "cannot finish " + path_);
    }
    if (control.Cancelled()) {  // the last chance, and that took a while
      return;
    }
    if (rename(tmp_.c_str(), path_.c_str())) {
      ThrowSystemError(errno, "cannot finish " + path_);
    }
    published_ = true;
  }

  size_t files_done() const override { return published_ ? 1 : 0; }
  bool IsComplete() const override { return published_; }

 private:
  // Finds out now, not in the middle, whether the disk has enough space.
  void Reserve() {
    if (object_.size == 0) {
      return;
    }
    // Returns the error, and doesn't set errno.
    const int error =
        posix_fallocate(file_.get(), 0, static_cast<off_t>(object_.size));
    if (error != 0) {
      ThrowSystemError(error, "cannot reserve " + HumanBytes(object_.size) +
                                  " for " + path_);
    }
  }

  ObjectRange RangeOf(const Task& t) const {
    return {t.offset, t.len, object_.size, object_.etag};
  }

  const S3Url url_;
  const ObjectInfo object_;  // when the download started
  const std::string path_;
  const std::string tmp_;
  const uint64_t part_size_;
  const uint32_t parts_;
  FileDescriptor file_;
  std::atomic<uint64_t> next_{0};
  std::atomic<uint32_t> to_write_;      // parts
  std::atomic<bool> published_{false};  // the file has its final name
};

}  // namespace

int DownloadOne(const Options& opt, const S3Url& from,
                const std::string& path) {
  if (from.key.empty() || from.key.ends_with('/')) {
    throw Error("cp downloads one object, not a prefix");
  }
  const std::string to = TypeOf(path) == PathType::kDirectory
                             ? JoinPath(path, BaseName(from.key))
                             : path;
  // It gets replaced, which would be the end of a pipe or of /dev/null.
  if (const PathType type = TypeOf(to);
      type != PathType::kMissing && type != PathType::kRegularFile) {
    throw Error(to + " is not a regular file");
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
