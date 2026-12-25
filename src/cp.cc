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

// Returns what is wrong with the object, or an empty string if it has this
// size.
std::string StoredSizeProblem(const std::optional<ObjectInfo>& object,
                              uint64_t size) {
  if (!object) {
    return "does not exist";
  }
  if (object->size != size) {
    return "has " + std::to_string(object->size) + " bytes instead of " +
           std::to_string(size);
  }
  return "";
}

// Throws Error unless the object that was uploaded is there with this size.
void CheckStoredSize(const Session& session, const S3Url& url, uint64_t size) {
  std::optional<ObjectInfo> object;
  AskAfterUpload([&] {
    object = HeadObject(*OpenControlConnection(session), url.bucket, url.key);
  });
  // The store has answered. So a wrong size is a failure of the upload, and not
  // a check that couldn't take place.
  const std::string problem = StoredSizeProblem(object, size);
  if (!problem.empty()) {
    throw Error(FormatS3Url(url.bucket, url.key) + " " + problem +
                ", although the server confirmed the upload");
  }
}

// Uploads the file. Throws Error or Interrupted.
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
  const RunStats stats = UploadFiles(session, files, to);
  CheckStoredSize(session, to, files.files().front().state.size);
  PrintResult("Uploaded", stats, options.transport, /*file_count=*/1);
}

// Downloads the object to a file or into a directory. Throws Error or
// Interrupted.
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
  const RunStats stats = DownloadObject(session, from, path);
  PrintResult("Downloaded", stats, options.transport, /*file_count=*/1);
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
