// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_cleanup.h"

#include <atomic>
#include <chrono>
#include <cstddef>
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
  // Returns one of them, by its number from 0 to `count` - 1.
  std::function<Version(size_t)> target;
  // Tells the user where they are.
  std::string description;
};

// Deletes objects. If one can't be deleted, the others still have to go, so a
// failure doesn't end the run.
class DeleteSource : public Source {
 public:
  // `targets` must outlive this.
  explicit DeleteSource(const Targets* targets) : targets_(*targets) {}

  bool UsesBuffers() const override { return false; }

  bool Next(Task& task, char* /*buffer*/) override {
    const size_t index = next_++;
    if (index >= targets_.count) {
      return false;
    }
    const Version version = targets_.target(index);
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
    if (response.status != 404) {  // Otherwise it is gone already.
      AddFailure(problem);
    }
    return true;
  }

  // Call these two only after the run.
  size_t failures() const { return failures_; }
  const std::string& first_problem() const { return first_problem_; }

 private:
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

// Returns what went wrong, or an empty string.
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

// Is for a bucket that turned out to keep versions. Returns what went wrong.
std::string DeleteVersions(Engine& engine, const BenchSource& bench,
                           Targets targets) {
  targets.count = bench.versions().size();
  targets.target = [&](size_t number) { return bench.versions()[number]; };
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
  targets.description = "objects whose names start with s3://" + url.bucket +
                        "/" + bench.prefix();
  if (!bench.versions().empty()) {
    return DeleteVersions(engine, bench, targets);
  }

  targets.count = bench.attempted();
  targets.target = [&](size_t number) {
    return Version{bench.KeyOf(number), ""};
  };
  std::string problem = DeleteAll(engine, targets);
  if (bench.in_doubt().empty()) {
    return problem;
  }
  std::this_thread::sleep_for(std::chrono::duration<double>(kLateUpload));
  targets.count = bench.in_doubt().size();
  targets.target = [&](size_t number) {
    return Version{bench.KeyOf(bench.in_doubt()[number]), ""};
  };
  const std::string late_problem = DeleteAll(engine, targets);
  return FirstNonEmpty({problem, late_problem});
}

}  // namespace verbs3
