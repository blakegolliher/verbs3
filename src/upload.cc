// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Uploads of one file or a directory tree
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <filesystem>
#include <limits>
#include <mutex>
#include <vector>

#include "commands.h"
#include "engine.h"
#include "local_files.h"
#include "ops.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

namespace fs = std::filesystem;

namespace {

constexpr double kAbortSeconds = 60;  // for cleaning up after a failed upload

// A file while it is being uploaded. Several slots work on it at the same time,
// and its parts can end in any order:
// - Next() creates it together with its first part.
// - The first Fill() opens the file and, if there are several parts, starts the
//   multipart upload.
// - The Fill() that ends last, when to_read gets 0, makes sure that the file
//   didn't change, and closes it.
// - Every Finish() stores the ETag of its own part.
// - The Finish() that comes last, when to_finish gets 0, knows that all parts
//   are stored. If there are several, its Drain() completes the multipart
//   upload.
// - FileDone() counts the file as uploaded and destroys this. What still exists
//   after an error has to be aborted.
struct FileUpload {
  FileUpload(const LocalFile& f, const std::string& file_path,
             const std::string& object_key, uint32_t part_count)
      : file(f),
        path(file_path),
        key(object_key),
        parts(part_count),
        to_read(part_count),
        to_finish(part_count) {}
  ~FileUpload() { CloseFile(); }
  FileUpload(const FileUpload&) = delete;
  FileUpload& operator=(const FileUpload&) = delete;

  void CloseFile() {
    if (fd >= 0) {
      close(fd);
    }
    fd = -1;
  }

  const LocalFile& file;
  const std::string path, key;
  const uint32_t parts;

  std::mutex mutex;  // for opening the file and creating the multipart upload
  int fd = -1;
  std::string upload_id;  // empty if there is only one part
  std::vector<std::string> etags;
  std::atomic<uint32_t> to_read, to_finish;  // parts
  // of completing the multipart upload
  std::atomic<bool> outcome_unknown{false};
};

// Hands out the files part by part, in order.
class UploadSource : public Source {
 public:
  UploadSource(const FileSet& set, const S3Url& to, uint64_t part_size)
      : set_(set), to_(to), part_size_(part_size), uploads_(set.files.size()) {}

  bool Next(Task& t, char*) override {
    const std::lock_guard lock(mutex_);
    if (current_ == set_.files.size()) {
      return false;
    }
    const LocalFile& file = set_.files[current_];
    const uint32_t parts = PartCount(file.state.size, part_size_);
    if (next_part_ == 0) {
      uploads_[current_] = std::make_unique<FileUpload>(
          file, set_.PathOf(file), to_.key + file.name, parts);
    }
    t.item = current_;
    t.part = next_part_++;
    t.offset = t.part * part_size_;
    t.len = std::min(part_size_, file.state.size - t.offset);
    t.transfer = Transfer::kUpload;
    t.req.method = "PUT";
    t.req.bucket = to_.bucket;
    t.req.key = uploads_[current_]->key;
    if (next_part_ == parts) {
      next_part_ = 0;
      current_++;
    }
    return true;
  }

  bool NeedsFill(const Task&) override { return true; }

  void Fill(Task& t, char* buf, S3Conn& control) override {
    FileUpload& f = *uploads_[t.item];
    BeginFile(f, control);
    if (f.parts > 1) {
      t.req.query = {{"partNumber", std::to_string(t.part + 1)},
                     {"uploadId", f.upload_id}};
    }
    if (!ReadPart(t, f, buf, control)) {
      return;
    }
    if (--f.to_read == 0) {
      // All parts are read. If the file changed since its size was looked up,
      // the object could be a mix.
      if (!StateOf(f.fd, f.path).SameContent(f.file.state)) {
        throw Error(f.path + " changed before or while it was being uploaded");
      }
      f.CloseFile();
    }
  }

  FinishAction Finish(Task& t, const S3Response& r, char*) override {
    FileUpload& f = *uploads_[t.item];
    if (f.parts > 1) {
      f.etags[t.part] = r.Header("etag");
      if (f.etags[t.part].empty()) {
        throw Error(
            StrFormat("the server stored part %u of s3://%s/%s, but sent no "
                      "ETag, so the upload can't be completed",
                      t.part + 1, to_.bucket.c_str(), f.key.c_str()));
      }
    }
    if (--f.to_finish) {
      return FinishAction::kComplete;
    }
    if (f.parts > 1) {
      return FinishAction::kDrain;  // which completes the multipart upload
    }
    FileDone(t.item);
    return FinishAction::kComplete;
  }

  void Drain(Task& t, char*, S3Conn& control) override {
    FileUpload& f = *uploads_[t.item];
    try {
      CompleteUpload(control, to_.bucket, f.key, f.upload_id, f.etags);
    } catch (const OutcomeUnknown&) {
      f.outcome_unknown = true;
      throw;
    }
    FileDone(t.item);
  }

  // What became of a multipart upload is known, or see `outcome_unknown`.
  void Abandoned(const Task& t) override {
    if (uploads_[t.item]->parts == 1) {
      const std::lock_guard lock(mutex_);
      in_doubt_.push_back(t.item);
    }
  }

  size_t files_done() const override { return files_done_; }
  bool IsComplete() const override { return files_done_ == set_.files.size(); }

  // After an error or Ctrl-C: names the objects that may be stored or not
  void ReportInDoubt() const noexcept {
    const size_t named = std::min<size_t>(in_doubt_.size(), 10);
    for (size_t i = 0; i < named; i++) {
      fprintf(stderr,
              "verbs3: it is unknown whether the upload of s3://%s/%s "
              "succeeded. Check the object before you use it.\n",
              to_.bucket.c_str(), uploads_[in_doubt_[i]]->key.c_str());
    }
    if (in_doubt_.size() > named) {
      fprintf(stderr, "verbs3: the same goes for %zu more uploads\n",
              in_doubt_.size() - named);
    }
  }

  // After an error or Ctrl-C. Doesn't throw, so that this error stays the one
  // that the user sees at the end.
  void AbortUnfinished(const S3Config& s3) noexcept {
    try {
      TryToAbortUnfinished(s3);
    } catch (const std::exception& e) {
      fprintf(stderr, "verbs3: could NOT abort all unfinished uploads: %s\n",
              e.what());
    }
  }

 private:
  // The first slot that comes here does this for all
  void BeginFile(FileUpload& f, S3Conn& control) {
    const std::lock_guard lock(f.mutex);
    if (f.fd < 0) {
      f.fd = OpenDirect(f.path, O_RDONLY);
    }
    if (f.parts > 1 && f.upload_id.empty()) {
      f.etags.resize(f.parts);
      f.upload_id = CreateUpload(control, to_.bucket, f.key);
    }
  }

  // False if cancelled before the end
  static bool ReadPart(const Task& t, const FileUpload& f, char* buf,
                       const S3Conn& control) {
    for (size_t got = 0; got < t.len;) {
      if (control.Cancelled()) {
        return false;
      }
      const size_t want =
          RoundUp(std::min<uint64_t>(kDiskChunk, t.len - got), kDiskBlock);
      const ssize_t n =
          pread(f.fd, buf + got, want, static_cast<off_t>(t.offset + got));
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0) {
        ThrowSystemError(errno, "cannot read " + f.path);
      }
      if (n == 0) {
        throw Error(f.path +
                    " got shorter before or while it was being uploaded");
      }
      got += static_cast<size_t>(n);
    }
    return true;
  }

  void FileDone(size_t file) {
    uploads_[file].reset();  // this was the last part, so nobody else uses it
    files_done_++;
  }

  void TryToAbortUnfinished(const S3Config& s3) {
    const double deadline = Now() + kAbortSeconds;  // for all of them
    std::unique_ptr<S3Conn> c;
    for (const auto& f : uploads_) {
      if (!f || f->upload_id.empty()) {
        continue;
      }
      if (f->outcome_unknown) {
        fprintf(stderr,
                "verbs3: left the upload of s3://%s/%s alone, upload ID %s\n",
                to_.bucket.c_str(), f->key.c_str(), f->upload_id.c_str());
        continue;
      }
      if (!c) {
        c = std::make_unique<S3Conn>(s3, 0);
        c->CancelAt(deadline);
      }
      if (AbortUpload(*c, to_.bucket, f->key, f->upload_id)) {
        fprintf(stderr, "verbs3: aborted the unfinished upload of %s\n",
                f->key.c_str());
      } else {
        fprintf(
            stderr,
            "verbs3: could NOT abort the upload of s3://%s/%s, upload ID %s\n",
            to_.bucket.c_str(), f->key.c_str(), f->upload_id.c_str());
      }
    }
  }

  const FileSet& set_;
  const S3Url to_;  // the key is the beginning of every key
  const uint64_t part_size_;
  std::mutex mutex_;        // for the next three
  size_t current_ = 0;      // the file that Next() hands out
  uint32_t next_part_ = 0;  // and its part
  std::vector<size_t>
      in_doubt_;  // files whose only request had no clear result
  // by file, null before and after its upload
  std::vector<std::unique_ptr<FileUpload>> uploads_;
  std::atomic<size_t> files_done_{0};
};

RunStats Upload(const Options& opt, const Session& s, const FileSet& set,
                const S3Url& to) {
  const double t0 = Now();
  uint64_t largest = 0;
  for (const LocalFile& f : set.files) {
    largest = std::max(largest, f.state.size);
  }
  const uint64_t part = ChoosePartSize(opt, largest);
  Totals t;
  for (const LocalFile& f : set.files) {
    Add(t, f.state.size, part);
  }
  Engine engine(s.s3, EngineConfigFor(opt, s, t, part), s.rdma.get());
  PrintSetup(opt, s, engine, Now() - t0);

  UploadSource source(set, to, part);
  try {
    const Progress progress{"Uploading", t.bytes, set.files.size()};
    return RunTransfer(opt, s, engine, source, &progress);
  } catch (...) {
    printf("\n");
    source.ReportInDoubt();
    source.AbortUnfinished(s.s3);
    throw;
  }
}

// Runs the check that follows an upload. Whatever happens there can't undo the
// upload.
template <typename Check>
auto VerifyUpload(Check check) {
  try {
    return check();
  } catch (const Interrupted&) {
    throw Interrupted(". Everything was uploaded, but it is not verified.");
  } catch (const Error& e) {
    throw Error(
        std::string("everything was uploaded, but it is not verified: ") +
        e.what());
  }
}

// Removes the files that the bucket has with the same size and a later date.
// That is all it looks at, and a file can still change afterwards.
size_t RemoveUnchanged(FileSet& set, S3Conn& control, const S3Url& to) {
  std::vector<bool> up_to_date(set.files.size());
  ListObjects(control, to.bucket, to.key, [&](const ListedObject& object) {
    if (!object.key.starts_with(to.key)) {
      return;
    }
    if (const LocalFile* f = set.Find(object.key.substr(to.key.size()))) {
      up_to_date[static_cast<size_t>(f - set.files.data())] =
          object.size == f->state.size &&
          object.modified > f->state.modified.tv_sec;
    }
  });
  // The listing can take minutes. So look at the files again: what changed
  // since then has to be uploaded.
  std::vector<LocalFile> rest;
  for (size_t i = 0; i < set.files.size(); i++) {
    ThrowIfInterrupted();
    LocalFile& f = set.files[i];
    const FileState current = StateOf(set.PathOf(f));
    if (up_to_date[i] && current == f.state) {
      continue;
    }
    f.state = current;
    rest.push_back(std::move(f));
  }
  const size_t removed = set.files.size() - rest.size();
  set.files = std::move(rest);
  return removed;
}

// Returns how many objects are missing or have the wrong size, after printing
// each of them.
size_t CountWrongObjects(FileSet& set, S3Conn& control, const S3Url& to) {
  constexpr uint64_t kMissing = std::numeric_limits<uint64_t>::max();
  std::vector<uint64_t> stored(set.files.size(), kMissing);
  ListObjects(control, to.bucket, to.key, [&](const ListedObject& object) {
    if (object.key.starts_with(to.key)) {
      if (const LocalFile* f = set.Find(object.key.substr(to.key.size()))) {
        stored[static_cast<size_t>(f - set.files.data())] = object.size;
      }
    }
  });
  size_t wrong = 0;
  for (size_t i = 0; i < stored.size(); i++) {
    const uint64_t size = set.files[i].state.size;
    if (stored[i] == size) {
      continue;
    }
    wrong++;
    const std::string problem =
        stored[i] == kMissing ? "missing in the bucket"
                              : "stored with " + std::to_string(stored[i]) +
                                    " bytes instead of " + std::to_string(size);
    fprintf(stderr, "verbs3: %s%s is %s\n", to.key.c_str(),
            set.files[i].name.c_str(), problem.c_str());
  }
  return wrong;
}

}  // namespace

int UploadOne(const Options& opt, const std::string& path, S3Url to) {
  if (!fs::is_regular_file(path)) {
    throw Error(fs::is_directory(path)
                    ? path + " is a directory. Use: verbs3 sync"
                    : "no such file: " + path);
  }
  if (to.key.empty() || to.key.back() == '/') {
    to.key += fs::path(path).filename();
  }
  const Session s(opt);
  // no name, because path and key are already complete
  const FileSet set{path, {{"", StateOf(path)}}};
  const RunStats st = Upload(opt, s, set, to);
  const auto o = VerifyUpload(
      [&] { return HeadObject(*ControlConnection(s), to.bucket, to.key); });
  if (!o) {
    throw Error("s3://" + to.bucket + "/" + to.key +
                " does not exist, although the server confirmed the upload");
  }
  if (o->size != set.files[0].state.size) {
    throw Error("the stored object has the wrong size");
  }
  PrintResult("Uploaded", st, opt.transport, 1);
  return 0;
}

int RunSync(const Options& opt) {
  if (opt.args[0].starts_with("s3://")) {
    throw Error(
        "sync only uploads: verbs3 sync <directory> s3://bucket/prefix/");
  }
  if (!fs::is_directory(opt.args[0])) {
    throw Error("not a directory: " + opt.args[0]);
  }
  const S3Url to = ParseS3Prefix(opt.args[1]);
  auto [set, skipped] = ReadDirectory(opt.args[0]);

  const Session s(opt);
  const auto control = ControlConnection(s);
  const size_t unchanged =
      opt.skip_unchanged ? RemoveUnchanged(set, *control, to) : 0;
  for (const std::string& name : skipped) {
    printf("Skipped %s\n", name.c_str());
  }
  if (unchanged) {
    printf("Skipped %zu unchanged file%s\n", unchanged,
           unchanged == 1 ? "" : "s");
  }
  ThrowIfInterrupted();
  if (set.files.empty()) {
    printf("Nothing to upload.\n");
    return 0;
  }

  const RunStats st = Upload(opt, s, set, to);
  const size_t wrong = VerifyUpload(
      [&, &set = set] { return CountWrongObjects(set, *control, to); });
  PrintResult("Uploaded", st, opt.transport, set.files.size());
  if (wrong) {
    throw Error(
        StrFormat("%zu of %zu objects are missing or have the wrong size",
                  wrong, set.files.size()));
  }
  printf("Verified: all %zu objects are listed with the right size.\n",
         set.files.size());
  return 0;
}

}  // namespace verbs3
