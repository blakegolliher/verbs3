// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// For objects that check and bench write only to delete them again. That needs
// a bucket without versioning. In others, deleting an object only hides it: its
// data stays, and takes up space until somebody deletes the versions.
#ifndef VERBS3_SCRATCH_H_
#define VERBS3_SCRATCH_H_

#include <string>

#include "s3_connection.h"
#include "s3_message.h"

namespace verbs3 {

// Throws Error if the bucket keeps old versions of its objects, or once did.
// Call it before the first write. If the server doesn't tell, that is no error,
// because asking needs a permission of its own. Then this prints what can be
// left, and where: all objects that are going to be written have keys that
// start with `prefix`.
void RequireUnversionedBucket(S3Connection& connection,
                              const std::string& bucket,
                              const std::string& prefix);

// Returns the ID of the version that an upload created, also if the rest of the
// answer got lost. That is an empty string in a bucket without versioning.
std::string CreatedVersion(const S3Response& response);

// A server can finish an upload after its connection is gone, and store the
// object again that was just deleted. So whoever deletes the object of an
// upload without an answer does it again after so many seconds.
inline constexpr double kLateUploadSeconds = 2;

}  // namespace verbs3

#endif  // VERBS3_SCRATCH_H_
