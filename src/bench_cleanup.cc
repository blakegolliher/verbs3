// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_cleanup.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "bench_source.h"
#include "engine.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "s3_url.h"
#include "scratch.h"
#include "source.h"
#include "util.h"

namespace verbs3 {
namespace {

using Version = BenchSource::Version;

// Deleting the objects takes a few seconds, unless the server is in trouble.
constexpr double kCleanupSeconds = 300;

// What has to go. There can be millions of objects, so this is no list of them.
struct Targets {
  std::string bucket;
  size_t count = 0;
  // Returns one of them, by its index from 0 to `count` - 1.
  std::function<Version(size_t)> version_at;
  // Says for the user what they are and where.
  std::string description;
};

// Deletes objects. If one can't be deleted, the others still have to go, so a
// failure doesn't end the run.
class DeleteSource : public Source {
 public:
  // `targets` must outlive this.
  explicit DeleteSource(const Targets* targets) : targets_(*targets) {}
  DeleteSource(const DeleteSource&) = delete;
  DeleteSource& operator=(const DeleteSource&) = delete;

  bool UsesBuffers() const override { return false; }

  bool Next(Task& task, char* /*buffer*/) override {
    const size_t index = next_++;
    if (index >= targets_.count) {
      return false;
    }
    const Version version = targets_.version_at(index);
    task.request.method = "DELETE";
    task.request.bucket = targets_.bucket;
    task.request.key = version.key;
    if (!version.id.empty()) {
      task.request.query = {{"versionId", version.id}};
    }
    return true;
  }

  FinishAction Finish(Task& task, const S3Response& response,
                      char* /*buffer*/) override {
    const bool names_version = !task.request.query.empty();
    const std::string problem =
        names_version ? "" : KeptVersionProblem(response);
    if (!problem.empty()) {
      AddFailure(problem);
    }
    return FinishAction::kComplete;
  }

  bool Tolerate(const Task& /*task*/, const S3Response& response,
                const std::string& problem) override {
    if (response.status != kNotFound) {  // Otherwise it is gone already.
      AddFailure(problem);
    }
    return true;
  }

  // Call these two only after the run.
  size_t failures() const { return failures_; }
  const std::string& first_problem() const { return first_problem_; }

 private:
  static constexpr int kNotFound = 404;

  // Notes that something can be left. Any thread can call this.
  void AddFailure(const std::string& problem) {
    const std::lock_guard lock(mutex_);
    if (failures_ == 0) {
      first_problem_ = problem;
    }
    ++failures_;
  }

  const Targets& targets_;
  std::atomic<size_t> next_{0};
  std::mutex mutex_;
  size_t failures_ = 0;        // Guarded by mutex_ during the run.
  std::string first_problem_;  // Guarded by mutex_ during the run.
};

// Deletes the targets. Returns what went wrong, or an empty string.
std::string DeleteAll(Engine& engine, const Targets& targets) {
  DeleteSource source(&targets);
  try {
    engine.CleanUp(source, kCleanupSeconds);
  } catch (const std::exception& e) {
    return StrFormat("could not delete all of the %zu ", targets.count) +
           targets.description + ": " + e.what();
  }
  if (source.failures() > 0) {
    return StrFormat("could not delete %zu of %zu ", source.failures(),
                     targets.count) +
           targets.description + ": " + source.first_problem();
  }
  return "";
}

// Deletes the versions in a bucket that turned out to keep them. Returns what
// went wrong, or an empty string.
std::string DeleteVersions(Engine& engine, const BenchSource& bench,
                           Targets targets) {
  targets.count = bench.versions().size();
  targets.version_at = [&bench](size_t index) {
    return bench.versions()[index];
  };
  std::string problem = DeleteAll(engine, targets);
  // Without its ID, nobody can delete a version, except by deleting versions of
  // which nobody knows whose they are.
  const size_t unknown = bench.unknown_versions();
  if (unknown > 0) {
    problem += (problem.empty() ? "" : "; and ") +
               StrFormat("up to %zu more versions may be left of ", unknown) +
               targets.description +
               ": the server didn't say which ones these uploads created";
  }
  return problem;
}

}  // namespace

std::string DeleteBenchObjects(Engine& engine, const BenchSource& bench,
                               const S3Url& url) {
  Targets targets;
  targets.bucket = url.bucket;
  targets.description = "objects whose names start with " +
                        FormatS3Url(url.bucket, bench.prefix());
  if (!bench.versions().empty()) {
    return DeleteVersions(engine, bench, targets);
  }

  targets.count = bench.attempted();
  targets.version_at = [&bench](size_t index) {
    return Version{.key = bench.KeyOf(index), .id = ""};
  };
  std::string problem = DeleteAll(engine, targets);
  if (bench.in_doubt().empty()) {
    return problem;
  }
  std::this_thread::sleep_for(
      std::chrono::duration<double>(kLateUploadSeconds));
  targets.count = bench.in_doubt().size();
  targets.version_at = [&bench](size_t index) {
    return Version{.key = bench.KeyOf(bench.in_doubt()[index]), .id = ""};
  };
  const std::string late_problem = DeleteAll(engine, targets);
  std::fprintf(stderr,
               "verbs3: %zu upload%s got no clear answer. If the server stores "
               "an object later than now, it stays. Then look for %s\n",
               targets.count, targets.count == 1 ? "" : "s",
               targets.description.c_str());
  return FirstNonEmpty({problem, late_problem});
}

}  // namespace verbs3
