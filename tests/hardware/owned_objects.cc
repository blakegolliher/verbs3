// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/owned_objects.h"

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "cancel.h"
#include "s3_config.h"
#include "s3_connection.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "scratch.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr int kDeleteAttempts = 3;

// Returns a number that no other run has, for a prefix.
std::string RandomId() {
  uint64_t id = 0;
  FillRandom(&id, sizeof(id));
  return StrFormat("%016" PRIx64, id);
}

// Returns why the object may still exist, or an empty string if it is gone.
std::string DeleteAndConfirm(S3Connection& connection,
                             const std::string& bucket,
                             const std::string& key) {
  try {
    for (int attempt = 1; attempt <= kDeleteAttempts; ++attempt) {
      std::string problem = DeleteObject(connection, bucket, key);
      if (!problem.empty()) {
        return problem;
      }
      if (!HeadObject(connection, bucket, key)) {
        return "";
      }
      // An upload that got no answer may have arrived just now.
      connection.Pause(RetryDelay(attempt));
    }
  } catch (const Error& e) {
    return e.what();
  }
  return "it still exists";
}

}  // namespace

OwnedObjects::OwnedObjects(const S3Config* config, const S3Url& parent,
                           const std::string& test)
    : config_(*config),
      bucket_(parent.bucket),
      prefix_(parent.key + test + "-" + RandomId() + "/") {
  S3Connection connection(&config_, /*index=*/0);
  RequireUnversionedBucket(connection, bucket_, prefix_);
  // Somebody has to find them if this process gets killed.
  std::printf("The objects of this run are below %s\n",
              FormatS3Url(bucket_, prefix_).c_str());
  std::fflush(stdout);
}

std::string OwnedObjects::Claim(const std::string& name) {
  const std::string key = prefix_ + name;
  const std::lock_guard lock(mutex_);
  keys_.insert(key);
  return key;
}

bool OwnedObjects::DeleteAll(double seconds) {
  const std::lock_guard lock(mutex_);
  if (keys_.empty()) {
    return true;
  }
  S3Connection connection(&config_, /*index=*/0);
  connection.CancelAt(Now() + seconds);
  size_t left = 0;
  for (const std::string& key : keys_) {
    const std::string problem = DeleteAndConfirm(connection, bucket_, key);
    if (!problem.empty()) {
      ++left;
      std::printf("  NOT DELETED  %s: %s\n", FormatS3Url(bucket_, key).c_str(),
                  problem.c_str());
    }
  }
  if (left > 0) {
    std::printf("  %zu of this run's %zu objects may be left below %s\n", left,
                keys_.size(), FormatS3Url(bucket_, prefix_).c_str());
  }
  return left == 0;
}

}  // namespace verbs3
