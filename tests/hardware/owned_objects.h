// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which objects a test may delete: those that it tried to write itself, below a
// prefix that no other run uses. Never what a prefix happens to contain.
#ifndef VERBS3_TESTS_HARDWARE_OWNED_OBJECTS_H_
#define VERBS3_TESTS_HARDWARE_OWNED_OBJECTS_H_

#include <mutex>
#include <set>
#include <string>

#include "s3.h"
#include "s3_url.h"

namespace verbs3 {

class OwnedObjects {
 public:
  // Objects go to <parent><test>-<random number>/, which this prints. Throws
  // Error if the bucket keeps old versions of its objects: deleting them would
  // only hide them. `config` has to outlive this object.
  OwnedObjects(const S3Config& config, const S3Url& parent,
               const std::string& test);

  // Records `name` as this run's own and returns its key. Call it before the
  // write is sent: a write that gets no answer may have stored something too.
  // Can be called from several threads.
  std::string Claim(const std::string& name);

  // Deletes the claimed keys and nothing else, and looks whether they are gone,
  // also as old versions.
  // Prints what is left. True if nothing is. A write that never got an answer
  // could still arrive later; no client can rule that out.
  bool DeleteAll();

  const std::string& bucket() const { return bucket_; }
  const std::string& prefix() const { return prefix_; }
  size_t size() const;

 private:
  const S3Config& config_;
  const std::string bucket_;
  const std::string prefix_;
  mutable std::mutex mutex_;
  std::set<std::string> keys_;  // guarded by mutex_
};

}  // namespace verbs3

#endif  // VERBS3_TESTS_HARDWARE_OWNED_OBJECTS_H_
