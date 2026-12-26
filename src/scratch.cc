// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "scratch.h"

#include <cstdio>
#include <string>

#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "util.h"

namespace verbs3 {
namespace {

// Throws Error that says why the bucket can't be used. `status` is what S3
// calls the state of its versioning.
[[noreturn]] void ThrowVersioned(const std::string& bucket,
                                 const std::string& status) {
  throw Error("versioning is '" + status + "' for s3://" + bucket +
              ", so the data of this test would stay there after its objects "
              "are deleted. Use a bucket without versioning.");
}

}  // namespace

void RequireUnversionedBucket(S3Connection& connection,
                              const std::string& bucket,
                              const std::string& prefix) {
  const VersioningStatus status = GetVersioningStatus(connection, bucket);
  switch (status.versioning) {
    case Versioning::kNeverEnabled:
      return;
    case Versioning::kUnknown:
      std::printf(
          "Note: can't find out whether s3://%s keeps old versions of its "
          "objects (%s). If it does, some of those whose names start with "
          "s3://%s/%s can be left after this test.\n",
          bucket.c_str(), status.problem.c_str(), bucket.c_str(),
          prefix.c_str());
      return;
    case Versioning::kEnabled:
      ThrowVersioned(bucket, "Enabled");
    case Versioning::kSuspended:
      ThrowVersioned(bucket, "Suspended");
  }
}

std::string CreatedVersion(const S3Response& response) {
  return IsSuccessStatus(response.status) ? response.Header("x-amz-version-id")
                                          : "";
}

}  // namespace verbs3
