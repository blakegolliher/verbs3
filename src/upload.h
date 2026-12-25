// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Uploads files. Which ones, and what has to be checked before and after that,
// is up to the commands: see cp.h and sync.h.
#ifndef VERBS3_UPLOAD_H_
#define VERBS3_UPLOAD_H_

#include <functional>

#include "local_files.h"
#include "options.h"
#include "run_stats.h"
#include "s3_url.h"
#include "session.h"

namespace verbs3 {

// Uploads every file of the set. The key of an object is `to.key` with the name
// of the file behind it. If that fails or is interrupted, aborts what is
// unfinished, says which objects are in doubt, and throws Error or Interrupted.
RunStats UploadFiles(const Options& options, const Session& session,
                     const FileSet& files, const S3Url& to);

// Calls the check that follows an upload. Whatever happens there can't undo the
// upload, and what it throws says so then.
void VerifyUpload(const std::function<void()>& check);

}  // namespace verbs3

#endif  // VERBS3_UPLOAD_H_
