// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Multipart uploads: everything about them except the parts themselves.
#ifndef VERBS3_MULTIPART_H_
#define VERBS3_MULTIPART_H_

#include <string>
#include <vector>

#include "s3_connection.h"
#include "util.h"

namespace verbs3 {

// Starts a multipart upload. Returns its ID, which only the server understands.
// Throws Error, also if the answer is about another object. If an attempt gets
// no clear answer, there may be an upload with an unknown ID, which nobody can
// abort. This prints a warning then, also if a later attempt succeeds.
std::string CreateUpload(S3Connection& connection, const std::string& bucket,
                         const std::string& key);

// Says that nobody can tell whether a multipart upload was completed.
class OutcomeUnknown : public Error {
 public:
  explicit OutcomeUnknown(const std::string& what) : Error(what) {}
};

// Makes an object of the parts with these ETags. Returns only if the server
// confirmed that the object is complete. If its answer names a bucket and a
// key, they must be these. Not every server names them. Throws OutcomeUnknown
// if nobody can tell whether the object is complete, and any other Error if it
// certainly is not.
void CompleteUpload(S3Connection& connection, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags);

// Deletes the parts of an unfinished multipart upload. Returns as soon as
// nothing is left of it. Throws Error with the reason if that isn't sure.
void AbortUpload(S3Connection& connection, const std::string& bucket,
                 const std::string& key, const std::string& id);

}  // namespace verbs3

#endif  // VERBS3_MULTIPART_H_
