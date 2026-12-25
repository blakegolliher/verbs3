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

// Calls `ask`, which asks the store for what it has after an upload. If that
// fails or is interrupted, throws an Error or Interrupted that says that the
// upload took place, but isn't verified. So `ask` must not judge the answer.
void VerifyUpload(const std::function<void()>& ask);

}  // namespace verbs3

#endif  // VERBS3_UPLOAD_H_
