// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "cp.h"

#include <cstdint>
#include <optional>
#include <string>

#include "download.h"
#include "file.h"
#include "local_files.h"
#include "options.h"
#include "run_stats.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "session.h"
#include "transfer.h"
#include "upload.h"
#include "util.h"

namespace verbs3 {
namespace {

// Throws Error unless the object is there with the size of the file.
void CheckStoredSize(const Session& session, const S3Url& url, uint64_t size) {
  const std::optional<ObjectInfo> object =
      HeadObject(*OpenControlConnection(session), url.bucket, url.key);
  if (!object) {
    throw Error("s3://" + url.bucket + "/" + url.key +
                " does not exist, although the server confirmed the upload");
  }
  if (object->size != size) {
    throw Error("the stored object has the wrong size");
  }
}

void Upload(const Options& options, const std::string& path, S3Url to) {
  switch (TypeOf(path)) {
    case PathType::kRegularFile:
      break;
    case PathType::kDirectory:
      throw Error(path + " is a directory. Use: verbs3 sync");
    case PathType::kMissing:
      throw Error("no such file: " + path);
    case PathType::kOther:
      throw Error(path + " is not a regular file");
  }
  if (to.key.empty() || to.key.ends_with('/')) {
    to.key += BaseName(path);
  }
  const Session session(options);
  const FileSet files = FileSet::OfFile(path);
  const RunStats stats = UploadFiles(options, session, files, to);
  VerifyUpload(
      [&] { CheckStoredSize(session, to, files.files().front().state.size); });
  PrintResult("Uploaded", stats, options.transport, 1);
}

void Download(const Options& options, const S3Url& from,
              const std::string& to) {
  if (from.key.empty() || from.key.ends_with('/')) {
    throw Error("cp downloads one object, not a prefix");
  }
  const std::string path = TypeOf(to) == PathType::kDirectory
                               ? JoinPath(to, BaseName(from.key))
                               : to;
  // It gets replaced, which would be the end of a pipe or of /dev/null.
  const PathType type = TypeOf(path);
  if (type != PathType::kMissing && type != PathType::kRegularFile) {
    throw Error(path + " is not a regular file");
  }
  const Session session(options);
  const RunStats stats = DownloadObject(options, session, from, path);
  PrintResult("Downloaded", stats, options.transport, 1);
}

}  // namespace

int RunCp(const Options& options) {
  const std::string& from = options.arguments[0];
  const std::string& to = options.arguments[1];
  if (IsS3Url(from) == IsS3Url(to)) {
    throw Error("exactly one side of cp must be an s3:// URL");
  }
  if (IsS3Url(to)) {
    Upload(options, from, ParseS3Url(to));
  } else {
    Download(options, ParseS3Url(from), to);
  }
  return 0;
}

}  // namespace verbs3
