// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "scratch.h"

#include <cstdio>

#include "ops.h"
#include "util.h"

namespace verbs3 {

void RequireUnversionedBucket(S3Conn& c, const std::string& bucket,
                              const std::string& prefix) {
  const VersioningStatus v = GetVersioningStatus(c, bucket);
  if (!v.known) {
    printf(
        "Note: can't find out whether s3://%s keeps old versions of its "
        "objects (%s). If it does, some of those whose names start with "
        "s3://%s/%s can be left after this test.\n",
        bucket.c_str(), v.text.c_str(), bucket.c_str(), prefix.c_str());
  } else if (!v.text.empty()) {
    throw Error("versioning is '" + v.text + "' for s3://" + bucket +
                ", so the data of this test would stay there after its objects "
                "are deleted. Use a bucket without versioning.");
  }
}

std::string CreatedVersion(const S3Response& r) {
  return r.status / 100 == 2 ? r.Header("x-amz-version-id") : "";
}

}  // namespace verbs3
