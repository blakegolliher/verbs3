// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "scratch.h"

#include <cstdio>
#include <string>

#include "s3_connection.h"
#include "s3_operations.h"
#include "util.h"

namespace verbs3 {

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
      RefuseVersionedBucket("versioning is 'Enabled' for s3://" + bucket);
    case Versioning::kSuspended:
      RefuseVersionedBucket("versioning is 'Suspended' for s3://" + bucket);
  }
}

void RefuseVersionedBucket(const std::string& reason) {
  throw Error(reason +
              ", so the data of this test would stay there after its objects "
              "are deleted. Use a bucket without versioning.");
}

}  // namespace verbs3
