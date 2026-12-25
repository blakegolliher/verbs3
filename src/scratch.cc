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

void RequireUnversionedBucket(S3Connection& connection,
                              const std::string& bucket,
                              const std::string& prefix) {
  const VersioningStatus versioning = GetVersioningStatus(connection, bucket);
  if (!versioning.status) {
    std::printf(
        "Note: can't find out whether s3://%s keeps old versions of its "
        "objects (%s). If it does, some of those whose names start with "
        "s3://%s/%s can be left after this test.\n",
        bucket.c_str(), versioning.problem.c_str(), bucket.c_str(),
        prefix.c_str());
  } else if (!versioning.status->empty()) {
    throw Error("versioning is '" + *versioning.status + "' for s3://" +
                bucket +
                ", so the data of this test would stay there after its objects "
                "are deleted. Use a bucket without versioning.");
  }
}

std::string CreatedVersion(const S3Response& response) {
  return IsSuccessStatus(response.status) ? response.Header("x-amz-version-id")
                                          : "";
}

}  // namespace verbs3
