// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Uploads of one file or a directory tree
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "engine.h"
#include "ops.h"
#include "transfer.h"
#include "util.h"

namespace fs = std::filesystem;

namespace {

constexpr double ABORT_SECONDS = 60; // for cleaning up after a failed upload

struct File {
    fs::path path;
    std::string key;
    uint64_t size = 0;
    timespec mtime{};
    uint32_t parts = 1;
    uint32_t started = 0; // parts handed out; guarded by the source's mutex

    std::mutex mutex; // for opening the file and creating the multipart upload
    int fd = -1;
    std::string uploadId;
    std::vector<std::string> etags;
    std::atomic<uint32_t> toRead{0}, toFinish{0};
    std::atomic<bool> done{false};
    std::atomic<bool> outcomeUnknown{false}; // of completing the multipart upload
};
using Files = std::vector<std::unique_ptr<File>>;

// Hands out the files part by part, in order.
class UploadSource : public Source {
public:
    UploadSource(Files& files, const std::string& bucket, uint64_t partSize) :
        files_(files), bucket_(bucket), partSize_(partSize)
    {
        for(auto& f : files_)
            f->toRead = f->toFinish = f->parts = partCount(f->size, partSize);
    }
    ~UploadSource() override
    {
        for(auto& f : files_)
            if(f->fd >= 0)
                close(f->fd);
    }

    bool next(size_t, Task& t, char*) override
    {
        const std::lock_guard lock(mutex_);
        while(current_ < files_.size() && files_[current_]->started == files_[current_]->parts)
            current_++;
        if(current_ == files_.size())
            return false;
        File& f = *files_[current_];
        t.file = current_;
        t.part = f.started++;
        t.offset = t.part * partSize_;
        t.len = std::min(partSize_, f.size - t.offset);
        t.transfer = Transfer::kUpload;
        t.req.method = "PUT";
        t.req.bucket = bucket_;
        t.req.key = f.key;
        return true;
    }
    bool complete() const override { return filesDone == files_.size(); }

    std::atomic<size_t> filesDone{0};

    bool needsFill(const Task&) override { return true; }

    void fill(Task& t, char* buf, S3Conn& control) override
    {
        File& f = *files_[t.file];
        {
            const std::lock_guard lock(f.mutex);
            if(f.fd < 0)
                f.fd = openDirect(f.path, O_RDONLY);
            if(f.parts > 1 && f.uploadId.empty()) {
                f.etags.resize(f.parts);
                f.uploadId = createUpload(control, bucket_, f.key);
            }
        }
        if(f.parts > 1)
            t.req.query = {{"partNumber", std::to_string(t.part + 1)}, {"uploadId", f.uploadId}};
        for(size_t got = 0; got < t.len;) {
            if(control.cancelled())
                return;
            const size_t want = roundUp(std::min<uint64_t>(DISK_CHUNK, t.len - got), DISK_BLOCK);
            const ssize_t n = pread(f.fd, buf + got, want, off_t(t.offset + got));
            if(n < 0 && errno == EINTR)
                continue;
            if(n < 0)
                throwErrno("cannot read " + f.path.string());
            if(n == 0)
                throw Error(f.path.string() + " got shorter while it was being uploaded");
            got += n;
        }
        if(--f.toRead == 0) {
            // All parts are read. If the file changed meanwhile, the object would be a mix.
            struct stat st{};
            fstat(f.fd, &st);
            close(f.fd);
            f.fd = -1;
            if(uint64_t(st.st_size) != f.size || st.st_mtim.tv_sec != f.mtime.tv_sec ||
                st.st_mtim.tv_nsec != f.mtime.tv_nsec)
                throw Error(f.path.string() + " changed while it was being uploaded");
        }
    }

    FinishAction finish(Task& t, const S3Response& r, char*) override
    {
        File& f = *files_[t.file];
        if(f.parts > 1) {
            f.etags[t.part] = r.header("etag");
            if(f.etags[t.part].empty())
                throw Error(strf("the server stored part %u of s3://%s/%s, but sent no ETag, so the upload can't be "
                    "completed", t.part + 1, bucket_.c_str(), f.key.c_str()));
        }
        if(--f.toFinish)
            return FinishAction::kComplete;
        if(f.parts > 1)
            return FinishAction::kDrain;
        f.done = true;
        filesDone++;
        return FinishAction::kComplete;
    }

    void drain(Task& t, char*, S3Conn& control) override
    {
        File& f = *files_[t.file];
        try {
            completeUpload(control, bucket_, f.key, f.uploadId, f.etags);
        }
        catch(const OutcomeUnknown&) {
            f.outcomeUnknown = true;
            throw;
        }
        f.done = true;
        filesDone++;
    }

    // After an error or Ctrl-C. Doesn't throw, so that this error stays the one that the user sees at the end.
    void abortUnfinished(const S3Config& s3) noexcept
    {
        try {
            tryToAbortUnfinished(s3);
        }
        catch(const std::exception& e) {
            fprintf(stderr, "verbs3: could NOT abort all unfinished uploads: %s\n", e.what());
        }
    }

private:
    void tryToAbortUnfinished(const S3Config& s3)
    {
        const double deadline = now() + ABORT_SECONDS; // for all of them
        std::unique_ptr<S3Conn> c;
        for(auto& f : files_) {
            if(f->uploadId.empty() || f->done)
                continue;
            if(f->outcomeUnknown) {
                fprintf(stderr, "verbs3: left the upload of s3://%s/%s alone, upload ID %s\n", bucket_.c_str(),
                    f->key.c_str(), f->uploadId.c_str());
                continue;
            }
            if(!c) {
                c = std::make_unique<S3Conn>(s3, 0);
                c->cancelAt(deadline);
            }
            if(abortUpload(*c, bucket_, f->key, f->uploadId))
                fprintf(stderr, "verbs3: aborted the unfinished upload of %s\n", f->key.c_str());
            else
                fprintf(stderr, "verbs3: could NOT abort the upload of s3://%s/%s, upload ID %s\n", bucket_.c_str(),
                    f->key.c_str(), f->uploadId.c_str());
        }
    }

    Files& files_;
    const std::string bucket_;
    const uint64_t partSize_;
    std::mutex mutex_; // for the next two and File::started
    size_t current_ = 0;
};

RunStats upload(const Options& opt, const Session& s, const std::string& bucket, Files& files)
{
    const double t0 = now();
    uint64_t largest = 0;
    for(const auto& f : files)
        largest = std::max(largest, f->size);
    const uint64_t part = choosePartSize(opt, largest);
    Totals t;
    for(const auto& f : files)
        add(t, f->size, part);
    Engine engine(s.s3, engineConfig(opt, t, part), s.rdma.get());
    engine.connect(bucket);
    printSetup(opt, s, engine, std::min(part, std::max<uint64_t>(t.largest, 1)), now() - t0);

    UploadSource source(files, bucket, part);
    try {
        return runTransfer(opt, s, engine, source, {"Uploading", t.bytes, files.size(), &source.filesDone});
    }
    catch(...) {
        printf("\n");
        source.abortUnfinished(s.s3);
        throw;
    }
}

// Runs the check that follows an upload. The upload is over, so Ctrl-C can't undo it any more.
template<typename Check> auto verifyUpload(Check check)
{
    try {
        return check();
    }
    catch(const Interrupted&) {
        throw Interrupted(". Everything was uploaded, but it is not verified.");
    }
}

std::unique_ptr<File> localFile(const fs::path& path, const std::string& key)
{
    struct stat st{};
    if(stat(path.c_str(), &st))
        throwErrno("cannot read " + path.string());
    auto f = std::make_unique<File>();
    f->path = path;
    f->key = key;
    f->size = st.st_size;
    f->mtime = st.st_mtim;
    return f;
}

} // namespace

int uploadOne(const Options& opt, const std::string& file, S3Url to)
{
    const fs::path path = file;
    if(!fs::is_regular_file(path))
        throw Error(fs::is_directory(path) ? path.string() + " is a directory. Use: verbs3 sync" :
                                             "no such file: " + path.string());
    if(to.key.empty() || to.key.back() == '/')
        to.key += path.filename();
    Session s(opt, opt.rdma);
    Files files;
    files.push_back(localFile(path, to.key));
    const RunStats st = upload(opt, s, to.bucket, files);
    const auto o = verifyUpload([&] { return headObject(*controlConnection(s), to.bucket, to.key); });
    if(!o || o->size != files[0]->size)
        throw Error("the stored object has the wrong size");
    printResult("Uploaded", st, opt.rdma, 1);
    return 0;
}

int runSync(const Options& opt)
{
    if(opt.args.size() != 2 || opt.args[0].starts_with("s3://"))
        throw Error("usage: verbs3 sync <dir> s3://bucket/prefix/");
    const fs::path root = opt.args[0];
    const S3Url to = parseS3Prefix(opt.args[1]);
    if(!fs::is_directory(root))
        throw Error("not a directory: " + root.string());

    Files files;
    std::vector<std::string> skipped;
    for(const auto& e : fs::recursive_directory_iterator(root)) { // doesn't follow symlinks
        throwIfInterrupted();
        const std::string rel = e.path().lexically_relative(root);
        if(e.is_symlink())
            skipped.push_back(rel + " (symlink)");
        else if(e.is_regular_file())
            files.push_back(localFile(e.path(), to.key + rel));
        else if(!e.is_directory())
            skipped.push_back(rel + " (not a regular file)");
        else if(fs::is_empty(e.path()))
            skipped.push_back(rel + " (empty directory)");
    }
    std::sort(files.begin(), files.end(), [](auto& a, auto& b) { return a->key < b->key; });

    Session s(opt, opt.rdma);
    const auto control = controlConnection(s);
    size_t unchanged = 0;
    if(opt.skipUnchanged) {
        const auto remote = listPrefix(*control, to.bucket, to.key);
        unchanged = std::erase_if(files, [&](auto& f) {
            const auto it = remote.find(f->key);
            return it != remote.end() && it->second.size == f->size && it->second.modified > f->mtime.tv_sec;
        });
    }
    for(const auto& name : skipped)
        printf("Skipped %s\n", name.c_str());
    if(unchanged)
        printf("Skipped %zu unchanged file%s\n", unchanged, unchanged == 1 ? "" : "s");
    throwIfInterrupted();
    if(files.empty()) {
        printf("Nothing to upload.\n");
        return 0;
    }
    const RunStats st = upload(opt, s, to.bucket, files);

    const auto remote = verifyUpload([&] { return listPrefix(*control, to.bucket, to.key); });
    size_t wrong = 0;
    for(auto& f : files) {
        const auto it = remote.find(f->key);
        if(it != remote.end() && it->second.size == f->size)
            continue;
        wrong++;
        fprintf(stderr, "verbs3: %s is %s\n", f->key.c_str(), it == remote.end() ? "missing in the bucket" :
            ("stored with " + std::to_string(it->second.size) + " bytes instead of " + std::to_string(f->size)).c_str());
    }
    printResult("Uploaded", st, opt.rdma, files.size());
    if(wrong)
        throw Error(strf("%zu of %zu objects are missing or have the wrong size", wrong, files.size()));
    printf("Verified: all %zu objects are listed with the right size.\n", files.size());
    return 0;
}
