// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// For objects that check and bench write only to delete them again. That needs
// a bucket without versioning. In others, deleting an object only hides it: its
// data stays, and takes up space until somebody deletes the versions.
#ifndef VERBS3_SCRATCH_H_
#define VERBS3_SCRATCH_H_

#include <string>

#include "s3.h"

namespace verbs3 {

// Call this before the first write. Throws Error if the bucket keeps old
// versions of its objects, or once did. Not to know it is no error, because
// asking needs a permission of its own. Then this prints what can be left, and
// where: all objects that are going to be written have keys that start with
// `prefix`.
void RequireUnversionedBucket(S3Conn& c, const std::string& bucket,
                              const std::string& prefix);

// The ID of the version that an upload created, also if the rest of the answer
// got lost. Empty in a bucket without versioning.
std::string CreatedVersion(const S3Response& r);

// A server can finish an upload after its connection is gone, and store the
// object again that was just deleted. So whoever deletes the object of an
// upload without an answer does it again after so many seconds.
inline constexpr double kLateUpload = 2;

}  // namespace verbs3

#endif  // VERBS3_SCRATCH_H_
