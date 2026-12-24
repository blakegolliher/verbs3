// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <unistd.h>

#include "engine.h"
#include "ops.h"
#include "range.h"
#include "transfer.h"
#include "util.h"

namespace fs = std::filesystem;

namespace {

// Downloads one object, part by part, into a temporary file. finish() refuses parts of another version. The drain() that
// ends last, when toWrite_ gets 0, gives the file its final name, and only that makes the download a success. Without it,
// the destructor removes the file.
class DownloadSource : public Source {
public:
    DownloadSource(const S3Url& from, const ObjectInfo& object, const fs::path& path, uint64_t partSize) :
        url_(from), object_(object), path_(path), tmp_(path.string() + strFormat(".verbs3-%d", getpid())),
        partSize_(partSize), parts_(partCount(object.size, partSize)), toWrite_(parts_)
    {
        fd_ = openDirect(tmp_, O_RDWR | O_CREAT | O_EXCL, 0666);
        // Doesn't set errno, but returns the error
        if(const int error = object_.size ? posix_fallocate(fd_, 0, off_t(object_.size)) : 0) {
            close(fd_);
            unlink(tmp_.c_str());
            throwSystemError(error, "cannot reserve " + humanBytes(object_.size) + " for " + path_.string());
        }
    }
    ~DownloadSource() override
    {
        close(fd_);
        if(!isComplete())
            unlink(tmp_.c_str());
    }

    bool next(Task& t, char*) override
    {
        const uint64_t part = next_++;
        if(part >= parts_)
            return false;
        t.part = uint32_t(part);
        t.offset = part * partSize_;
        t.len = std::min(partSize_, object_.size - t.offset);
        t.transfer = Transfer::kDownload;
        t.req.method = "GET";
        t.req.bucket = url_.bucket;
        t.req.key = url_.key;
        if(parts_ > 1)
            t.req.headers = rangeHeaders(rangeOf(t));
        return true;
    }

    FinishAction finish(Task& t, const S3Response& r, char*) override
    {
        std::string problem;
        if(parts_ > 1)
            problem = rangeProblem(rangeOf(t), r, std::holds_alternative<RdmaTransfer>(t.req.payload));
        else if(const std::string etag = r.header("etag"); !etag.empty() && !object_.etag.empty() && etag != object_.etag)
            problem = "the object changed while it was being downloaded";
        if(!problem.empty())
            throw Error("GET s3://" + url_.bucket + "/" + url_.key + ": " + problem);
        return FinishAction::kDrain;
    }

    void drain(Task& t, char* buf, S3Conn& control) override
    {
        // Whole blocks only; the surplus after the last byte is cut off below.
        const size_t padded = roundUp(t.len, DISK_BLOCK);
        memset(buf + t.len, 0, padded - t.len);
        for(size_t put = 0; put < padded;) {
            if(control.cancelled()) // the object may be entirely in memory by now, with much left to write
                return;
            const ssize_t n = pwrite(fd_, buf + put, std::min<uint64_t>(DISK_CHUNK, padded - put), off_t(t.offset + put));
            if(n < 0 && errno == EINTR)
                continue;
            if(n <= 0)
                throwSystemError(n < 0 ? errno : ENOSPC, "cannot write " + tmp_);
            put += n;
        }
        if(--toWrite_)
            return;
        if(ftruncate(fd_, off_t(object_.size)) || fsync(fd_) || rename(tmp_.c_str(), path_.c_str()))
            throwSystemError(errno, "cannot finish " + path_.string());
        published_ = true;
    }

    size_t files_done() const override { return published_ ? 1 : 0; }
    bool isComplete() const override { return published_; }

private:
    ObjectRange rangeOf(const Task& t) const { return {t.offset, t.len, object_.size, object_.etag}; }

    const S3Url url_;
    const ObjectInfo object_; // when the download started
    const fs::path path_;
    const std::string tmp_;
    const uint64_t partSize_;
    const uint32_t parts_;
    int fd_ = -1;
    std::atomic<uint64_t> next_{0};
    std::atomic<uint32_t> toWrite_;      // parts
    std::atomic<bool> published_{false}; // the file has its final name
};

} // namespace

int downloadOne(const Options& opt, const S3Url& from, const std::string& path)
{
    if(from.key.empty() || from.key.back() == '/')
        throw Error("cp downloads one object, not a prefix");
    const fs::path to = fs::is_directory(path) ? path / fs::path(from.key).filename() : fs::path(path);
    const Session s(opt);
    const double t0 = now();
    const auto object = headObject(*controlConnection(s), from.bucket, from.key);
    if(!object)
        throw Error("no such object: s3://" + from.bucket + "/" + from.key);
    const uint64_t part = choosePartSize(opt, object->size);
    if(object->size > part && !identifiesVersion(object->etag))
        throw Error("the server gives no strong ETag for s3://" + from.bucket + "/" + from.key + ", so several requests "
            "could return parts of different versions of it. Download it in one request, with --part-size " +
            std::to_string(object->size));
    Totals t;
    add(t, object->size, part);
    Engine engine(s.s3, engineConfigFor(opt, s, t, part), s.rdma.get());
    printSetup(opt, s, engine, now() - t0);

    DownloadSource source(from, *object, to, part);
    const Progress progress{"Downloading", object->size, 1};
    const RunStats st = runTransfer(opt, s, engine, source, &progress);
    printResult("Downloaded", st, opt.transport, 1);
    return 0;
}
