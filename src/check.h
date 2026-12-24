// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#pragma once
#include <cstddef>
#include <vector>

#include "nic.h"
#include "options.h"
#include "rdma.h"
#include "s3.h"

struct CheckTarget {
    const S3Config& s3;
    const std::vector<Nic>& nics;
    Rdma& rdma;
    S3Url parent; // the test object gets a random name below this
    int verbose = 0;
};
// Uploads, checks and downloads one object over one path, and deletes it again. Prints every step. Returns the number
// of steps that failed. Throws Error if there is no way to go on, and Interrupted.
int checkPath(const CheckTarget& target, size_t path);
