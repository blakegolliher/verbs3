// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Deletes what a benchmark wrote.
#ifndef VERBS3_BENCH_CLEANUP_H_
#define VERBS3_BENCH_CLEANUP_H_

#include <string>

#include "bench_source.h"
#include "engine.h"
#include "s3_url.h"

namespace verbs3 {

// Deletes every object and every version that the benchmark may have written,
// also after Ctrl-C. Returns what went wrong, or an empty string.
std::string DeleteBenchObjects(Engine& engine, const BenchSource& bench,
                               const S3Url& url);

}  // namespace verbs3

#endif  // VERBS3_BENCH_CLEANUP_H_
