// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "sync.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cancel.h"
#include "file.h"
#include "listing.h"
#include "local_files.h"
#include "options.h"
#include "run_stats.h"
#include "s3_connection.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "session.h"
#include "transfer.h"
#include "upload.h"
#include "util.h"

namespace verbs3 {
namespace {

// Calls `visit` for every object below `to` that belongs to a file of the set,
// with the index of that file. Throws Error or Interrupted.
void ForEachStoredFile(
    const FileSet& files, S3Connection& connection, const S3Url& to,
    const std::function<void(size_t, const ListedObject&)>& visit) {
  ListObjects(connection, to.bucket, to.key, [&](const ListedObject& object) {
    if (!object.key.starts_with(to.key)) {
      return;
    }
    const std::string_view name =
        std::string_view(object.key).substr(to.key.size());
    if (const std::optional<size_t> index = files.IndexOf(name)) {
      visit(*index, object);
    }
  });
}

// Returns true if --skip-unchanged can leave this file out: the object has its
// size and is newer. The same second isn't enough, because nobody knows which
// of the two came first.
//
// This proves nothing about the contents. An upload that a change of the file
// came too late for leaves an object that is newer than this change, too. So
// FileUpload::CheckAfterUpload() tells the user about every one of those.
bool LooksUnchanged(const FileState& local, const ListedObject& object) {
  return object.size == local.size && object.modified > local.modified.tv_sec;
}

// Removes the files that look unchanged. Returns how many that were. Throws
// Error or Interrupted.
size_t RemoveUnchanged(FileSet& files, S3Connection& connection,
                       const S3Url& to) {
  std::vector<bool> is_unchanged(files.files().size());
  ForEachStoredFile(files, connection, to,
                    [&](size_t index, const ListedObject& object) {
                      is_unchanged[index] =
                          LooksUnchanged(files.files()[index].state, object);
                    });
  // The listing can take minutes, and what changed since then has to be
  // uploaded.
  return files.RemoveUnchanged(is_unchanged);
}

// Prints every object that is missing or has the wrong size. Returns how many
// there are. Throws Error or Interrupted.
size_t ReportWrongObjects(const FileSet& files, S3Connection& connection,
                          const S3Url& to) {
  // By the index of the file. Nothing if there is no such object.
  std::vector<std::optional<uint64_t>> stored_sizes(files.files().size());
  ForEachStoredFile(files, connection, to,
                    [&](size_t index, const ListedObject& object) {
                      stored_sizes[index] = object.size;
                    });
  size_t wrong = 0;
  for (size_t i = 0; i < stored_sizes.size(); ++i) {
    const LocalFile& file = files.files()[i];
    const std::optional<uint64_t> stored = stored_sizes[i];
    if (stored == file.state.size) {
      continue;
    }
    ++wrong;
    const std::string problem =
        stored ? "stored with " + std::to_string(*stored) +
                     " bytes instead of " + std::to_string(file.state.size)
               : "missing in the bucket";
    std::fprintf(stderr, "verbs3: %s%s is %s\n", to.key.c_str(),
                 file.name.c_str(), problem.c_str());
  }
  return wrong;
}

// Prints what isn't going to be uploaded.
void PrintSkipped(const FileSet& files, size_t unchanged) {
  for (const std::string& name : files.skipped()) {
    std::printf("Skipped %s\n", name.c_str());
  }
  if (unchanged > 0) {
    std::printf("Skipped %zu unchanged file%s\n", unchanged,
                unchanged == 1 ? "" : "s");
  }
}

}  // namespace

int RunSync(const Options& options) {
  const std::string& directory = options.arguments[0];
  if (IsS3Url(directory)) {
    throw Error(
        "sync only uploads: verbs3 sync <directory> s3://bucket/prefix/");
  }
  if (TypeOf(directory) != PathType::kDirectory) {
    throw Error("not a directory: " + directory);
  }
  const S3Url to = ParseS3Prefix(options.arguments[1]);
  FileSet files = FileSet::OfDirectory(directory);

  const Session session(options);
  const std::unique_ptr<S3Connection> connection =
      OpenControlConnection(session);
  const size_t unchanged =
      options.skip_unchanged ? RemoveUnchanged(files, *connection, to) : 0;
  PrintSkipped(files, unchanged);
  ThrowIfInterrupted();
  const size_t file_count = files.files().size();
  if (file_count == 0) {
    std::printf("Nothing to upload.\n");
    return 0;
  }

  const RunStats stats = UploadFiles(session, files, to);
  size_t wrong = 0;
  AskAfterUpload([&] { wrong = ReportWrongObjects(files, *connection, to); });
  PrintResult("Uploaded", stats, options.transport, file_count);
  if (wrong > 0) {
    throw Error(
        StrFormat("%zu of %zu objects are missing or have the wrong size",
                  wrong, file_count));
  }
  std::printf("Verified: all %zu objects are listed with the right size.\n",
              file_count);
  return 0;
}

}  // namespace verbs3
