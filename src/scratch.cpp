// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "scratch.h"

#include <cstdio>

#include "ops.h"
#include "util.h"

void requireUnversionedBucket(S3Conn& c, const std::string& bucket)
{
    const VersioningStatus v = getVersioningStatus(c, bucket);
    if(!v.known)
        printf("Note: can't find out whether s3://%s keeps old versions of its objects (%s). If it does, the data of "
               "this test stays there after its objects are deleted.\n", bucket.c_str(), v.text.c_str());
    else if(!v.text.empty())
        throw Error("versioning is '" + v.text + "' for s3://" + bucket + ", so the data of this test would stay there "
            "after its objects are deleted. Use a bucket without versioning.");
}

std::string createdVersion(const S3Response& r)
{
    return r.httpSucceeded() ? r.header("x-amz-version-id") : "";
}
