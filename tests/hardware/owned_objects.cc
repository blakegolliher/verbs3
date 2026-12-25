// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "hardware/owned_objects.h"

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "s3_config.h"
#include "s3_connection.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "scratch.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr int kDeleteAttempts = 3;

std::string RandomId() {
  uint64_t id = 0;
  FillRandom(&id, sizeof(id));
  return StrFormat("%016" PRIx64, id);
}

// Returns why the object may still exist, or an empty string if it is gone.
std::string DeleteAndConfirm(S3Connection& connection,
                             const std::string& bucket,
                             const std::string& key) {
  S3Request request;
  request.bucket = bucket;
  request.key = key;
  std::string problem;
  for (int attempt = 0; attempt < kDeleteAttempts; ++attempt) {
    request.method = "DELETE";
    const S3Response deleted = connection.Run(request);
    request.method = "HEAD";
    const S3Response found = connection.Run(request);
    if (const std::string kept = KeptVersionProblem(deleted); !kept.empty()) {
      return kept;
    }
    if (found.status == 404) {
      return "";
    }
    problem = deleted.HttpSucceeded() ? "it still exists" : deleted.ErrorText();
  }
  return problem;
}

}  // namespace

OwnedObjects::OwnedObjects(const S3Config* config, const S3Url& parent,
                           const std::string& test)
    : config_(*config),
      bucket_(parent.bucket),
      prefix_(parent.key + test + "-" + RandomId() + "/") {
  S3Connection connection(&config_, 0);
  RequireUnversionedBucket(connection, bucket_, prefix_);
  // Somebody has to find them if this process gets killed.
  std::printf("The objects of this run are below s3://%s/%s\n", bucket_.c_str(),
              prefix_.c_str());
}

std::string OwnedObjects::Claim(const std::string& name) {
  const std::string key = prefix_ + name;
  const std::lock_guard lock(mutex_);
  keys_.insert(key);
  return key;
}

size_t OwnedObjects::size() const {
  const std::lock_guard lock(mutex_);
  return keys_.size();
}

bool OwnedObjects::DeleteAll() {
  const std::lock_guard lock(mutex_);
  if (keys_.empty()) {
    return true;
  }
  S3Connection connection(&config_, 0);
  size_t left = 0;
  for (const std::string& key : keys_) {
    const std::string problem = DeleteAndConfirm(connection, bucket_, key);
    if (!problem.empty()) {
      ++left;
      std::printf("  NOT DELETED  s3://%s/%s: %s\n", bucket_.c_str(),
                  key.c_str(), problem.c_str());
    }
  }
  if (left > 0) {
    std::printf(
        "  %zu of this run's %zu objects may be left below s3://%s/%s\n", left,
        keys_.size(), bucket_.c_str(), prefix_.c_str());
  }
  return left == 0;
}

}  // namespace verbs3
