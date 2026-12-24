// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 cp and verbs3 sync
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

#include "engine.h"
#include "ops.h"
#include "options.h"
#include "range.h"
#include "util.h"

namespace fs = std::filesystem;

namespace {

constexpr uint64_t MIB = 1024 * 1024;
constexpr uint64_t MAX_PARTS = 10000;
constexpr uint64_t DISK_BLOCK = 4096;      // O_DIRECT alignment
constexpr uint64_t DISK_CHUNK = 1 * MIB;   // size of one read or write call
constexpr double ABORT_SECONDS = 60;       // for cleaning up after a failed upload

[[noreturn]] void throwErrno(const std::string& what)
{
    throw Error(what + ": " + strerror(errno));
}

int openDirect(const std::string& path, int flags, mode_t mode = 0)
{
    int fd = open(path.c_str(), flags | O_DIRECT | O_CLOEXEC, mode);
    if(fd < 0 && errno == EINVAL) // e.g. tmpfs
        fd = open(path.c_str(), flags | O_CLOEXEC, mode);
    if(fd < 0)
        throwErrno("cannot open " + path);
    return fd;
}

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
class FileSource : public Source {
public:
    FileSource(Files& files, const std::string& bucket, uint64_t partSize) :
        files_(files), bucket_(bucket), partSize_(partSize)
    {
        for(auto& f : files_) {
            f->parts = uint32_t(std::max<uint64_t>(1, (f->size + partSize - 1) / partSize));
            f->toRead = f->toFinish = f->parts;
        }
    }
    ~FileSource() override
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
        t.req.bucket = bucket_;
        t.req.key = f.key;
        describeRequest(f, t);
        return true;
    }

    bool complete() const override { return filesDone == files_.size(); }

    std::atomic<size_t> filesDone{0};

protected:
    virtual void describeRequest(const File& f, Task& t) = 0;

    Files& files_;
    const std::string bucket_;
    const uint64_t partSize_;

private:
    std::mutex mutex_;
    size_t current_ = 0;
};

// ---- upload -------------------------------------------------------------------------------------

class UploadSource : public FileSource {
public:
    using FileSource::FileSource;

    void describeRequest(const File&, Task& t) override
    {
        t.req.method = "PUT";
        t.transfer = Transfer::kUpload;
    }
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
};

// ---- download -----------------------------------------------------------------------------------

class DownloadSource : public FileSource {
public:
    DownloadSource(Files& files, const std::string& bucket, uint64_t partSize, const std::string& etag) :
        FileSource(files, bucket, partSize), etag_(etag)
    {
        File& f = *files_[0];
        tmp_ = f.path.string() + strf(".verbs3-%d", getpid());
        f.fd = openDirect(tmp_, O_RDWR | O_CREAT | O_EXCL, 0666);
        if(f.size && posix_fallocate(f.fd, 0, off_t(f.size))) {
            unlink(tmp_.c_str());
            throw Error("not enough space for " + humanBytes(f.size) + " at " + f.path.string());
        }
    }
    ~DownloadSource() override
    {
        if(!tmp_.empty())
            unlink(tmp_.c_str());
    }

    void describeRequest(const File& f, Task& t) override
    {
        t.req.method = "GET";
        t.transfer = Transfer::kDownload;
        if(f.parts > 1)
            t.req.headers = rangeHeaders(rangeOf(f, t));
    }

    FinishAction finish(Task& t, const S3Response& r, char*) override
    {
        const File& f = *files_[t.file];
        std::string problem;
        if(f.parts > 1)
            problem = rangeProblem(rangeOf(f, t), r, std::holds_alternative<RdmaTransfer>(t.req.payload));
        else if(const std::string etag = r.header("etag"); !etag.empty() && !etag_.empty() && etag != etag_)
            problem = "the object changed while it was being downloaded";
        if(!problem.empty())
            throw Error("GET s3://" + bucket_ + "/" + f.key + ": " + problem);
        return FinishAction::kDrain;
    }

    void drain(Task& t, char* buf, S3Conn& control) override
    {
        File& f = *files_[t.file];
        // Whole blocks only; the surplus after the last byte is cut off below.
        const size_t padded = roundUp(t.len, DISK_BLOCK);
        memset(buf + t.len, 0, padded - t.len);
        for(size_t put = 0; put < padded;) {
            if(control.cancelled()) // the object may be entirely in memory by now, with much left to write
                return;
            const ssize_t n = pwrite(f.fd, buf + put, std::min<uint64_t>(DISK_CHUNK, padded - put), off_t(t.offset + put));
            if(n < 0 && errno == EINTR)
                continue;
            if(n <= 0)
                throwErrno("cannot write " + tmp_);
            put += n;
        }
        if(--f.toFinish)
            return;
        if(ftruncate(f.fd, off_t(f.size)) || fsync(f.fd) || rename(tmp_.c_str(), f.path.c_str()))
            throwErrno("cannot finish " + f.path.string());
        tmp_.clear();
        f.done = true;
        filesDone++;
    }

private:
    ObjectRange rangeOf(const File& f, const Task& t) const { return {t.offset, t.len, f.size, etag_}; }

    const std::string etag_; // of the object when its size was read
    std::string tmp_;
};

// ---- common -------------------------------------------------------------------------------------

struct Totals {
    uint64_t bytes = 0, parts = 0, largest = 0;
};

Totals totals(const Files& files, uint64_t partSize)
{
    Totals t;
    for(auto& f : files) {
        t.bytes += f->size;
        t.parts += std::max<uint64_t>(1, (f->size + partSize - 1) / partSize);
        t.largest = std::max(t.largest, f->size);
    }
    return t;
}

// The part size for this set of files, within the limits of S3 and of an RDMA token
uint64_t choosePartSize(const Options& opt, const Files& files)
{
    uint64_t part = roundUp(opt.partSize, DISK_BLOCK);
    const uint64_t largest = totals(files, part).largest;
    if(largest > part * MAX_PARTS) {
        part = roundUp(largest / MAX_PARTS + 1, MIB);
        printf("Part size raised to %s, because S3 allows at most 10,000 parts per object.\n", humanBytes(part).c_str());
    }
    if(part > MAX_TOKEN_BYTES)
        throw Error("a file is too large: it would need parts above 4 GiB - 64 KiB");
    return part;
}

// Don't set up more than the job can use.
EngineConfig engineConfig(const Options& opt, const Totals& t, uint64_t partSize)
{
    EngineConfig c;
    c.verbose = opt.verbose;
    c.partSize = std::max<uint64_t>(DISK_BLOCK, std::min(partSize, t.largest));
    c.threads = int(std::min<uint64_t>(opt.threads, std::max<uint64_t>(1, t.parts)));
    c.concurrency = int(std::min<uint64_t>(autoConcurrency(opt, c.partSize), (t.parts + c.threads - 1) / c.threads));
    return c;
}

void printSetup(const Options& opt, const Session& s, const Engine& e, uint64_t partSize, double seconds)
{
    if(opt.verbose)
        fputs(s.about().c_str(), stdout);
    printf("Setup took %.2f s: %zu %sbuffers of up to %s (%s%s), %zu connections\n", seconds, e.slots(),
        s.rdma ? "registered " : "", humanBytes(partSize).c_str(), humanBytes(e.bufferBytes()).c_str(),
        e.hugePages() ? ", huge pages" : "", e.slots());
}

void printResult(const char* verb, const RunStats& st, bool rdma, size_t files)
{
    const double rate = double(st.bytes) / st.seconds;
    printf("%s %s in %zu file%s in %.2f s: %.2f GB/s (%.1f Gb/s) over %s\n", verb, humanBytes(st.bytes).c_str(), files,
        files == 1 ? "" : "s", st.seconds, rate / 1e9, rate * 8 / 1e9, rdma ? "RDMA" : "TCP");
    printRetries(st.retries);
    const double both = st.waitingForDisk + st.waitingForNetwork;
    if(st.seconds > 0.5 && both > 0 && st.waitingForDisk / both > 0.6)
        printf("The local disk was the limit: on average %.0f%% of the active buffers were waiting for it, and only "
               "%.0f%% for the network.\n", 100 * st.waitingForDisk / both, 100 * st.waitingForNetwork / both);
}

RunStats upload(const Options& opt, Session& s, const std::string& bucket, Files& files)
{
    const double t0 = now();
    const uint64_t part = choosePartSize(opt, files);
    const Totals t = totals(files, part);
    Engine engine(s.s3, engineConfig(opt, t, part), s.rdma.get());
    engine.connect(bucket);
    printSetup(opt, s, engine, std::min(part, std::max<uint64_t>(t.largest, 1)), now() - t0);

    UploadSource source(files, bucket, part);
    const Progress progress{"Uploading", t.bytes, files.size(), &source.filesDone};
    const Counters before = opt.verbose ? readCounters(s.nics) : Counters{};
    try {
        const RunStats st = engine.run(source, &progress);
        if(opt.verbose && !s.nics.empty())
            printCounters(readCounters(s.nics) - before);
        return st;
    }
    catch(...) {
        printf("\n");
        source.abortUnfinished(s.s3);
        throw;
    }
}

// A connection for requests before and after the transfer, which end with Ctrl-C
std::unique_ptr<S3Conn> controlConnection(const Session& s)
{
    auto c = std::make_unique<S3Conn>(s.s3, 0);
    c->cancelOn(&interrupted);
    return c;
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

int uploadOne(const Options& opt, const fs::path& path, S3Url to)
{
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

int downloadOne(const Options& opt, const S3Url& from, fs::path to)
{
    if(from.key.empty() || from.key.back() == '/')
        throw Error("cp downloads one object, not a prefix");
    if(fs::is_directory(to))
        to /= fs::path(from.key).filename();
    Session s(opt, opt.rdma);
    const double t0 = now();
    std::string etag;
    Files files;
    {
        const auto o = headObject(*controlConnection(s), from.bucket, from.key);
        if(!o)
            throw Error("no such object: s3://" + from.bucket + "/" + from.key);
        auto f = std::make_unique<File>();
        f->path = to;
        f->key = from.key;
        f->size = o->size;
        etag = o->etag;
        files.push_back(std::move(f));
    }
    const uint64_t part = choosePartSize(opt, files);
    if(const uint64_t size = files[0]->size; size > part && !identifiesVersion(etag))
        throw Error("the server gives no strong ETag for s3://" + from.bucket + "/" + from.key + ", so several requests "
            "could return parts of different versions of it. Download it in one request, with --part-size " +
            std::to_string(size));
    const Totals t = totals(files, part);
    Engine engine(s.s3, engineConfig(opt, t, part), s.rdma.get());
    engine.connect(from.bucket);
    printSetup(opt, s, engine, std::min(part, std::max<uint64_t>(t.largest, 1)), now() - t0);

    DownloadSource source(files, from.bucket, part, etag);
    const Progress progress{"Downloading", t.bytes, 1, &source.filesDone};
    const Counters before = opt.verbose ? readCounters(s.nics) : Counters{};
    const RunStats st = engine.run(source, &progress);
    if(opt.verbose && !s.nics.empty())
        printCounters(readCounters(s.nics) - before);
    printResult("Downloaded", st, opt.rdma, 1);
    return 0;
}

} // namespace

int runCp(const Options& opt)
{
    if(opt.args.size() != 2)
        throw Error("usage: verbs3 cp <file> s3://bucket/key   or   verbs3 cp s3://bucket/key <file>");
    const bool from = opt.args[0].starts_with("s3://"), to = opt.args[1].starts_with("s3://");
    if(from == to)
        throw Error("exactly one side of cp must be an s3:// URL");
    return to ? uploadOne(opt, opt.args[0], parseS3Url(opt.args[1])) :
                downloadOne(opt, parseS3Url(opt.args[0]), opt.args[1]);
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
