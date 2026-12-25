// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// verbs3 bench: memory to memory, no disk
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>

#include "bench_report.h"
#include "bench_source.h"
#include "commands.h"
#include "engine.h"
#include "ops.h"
#include "s3_url.h"
#include "scratch.h"
#include "session.h"
#include "thread.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {

namespace {

// Each phase runs this long before measuring starts. Counting from a standing
// start would miss the requests that are in flight at the end, which is a lot
// of data with large parts. And after some idle minutes, a server can need more
// than a second until it takes uploads at full speed.
constexpr double kWarmup = 3;

// Deleting the objects takes a few seconds, unless the server is in trouble.
constexpr double kCleanupSeconds = 300;

// The CPU time since the start of the machine, or of the process, in seconds
struct CpuTime {
  double at = 0;  // when this was
  CpuCores used;  // seconds, not cores
};

// Nothing if the system doesn't tell
std::optional<CpuTime> ReadCpuTime() noexcept {
  try {
    std::ifstream f("/proc/stat");
    std::string name;
    double v[8] = {};  // user nice system idle iowait irq softirq steal
    f >> name;
    for (double& x : v) {
      f >> x;
    }
    rusage u{};
    if (!f || name != "cpu" || getrusage(RUSAGE_SELF, &u) != 0) {
      return std::nullopt;
    }
    const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
    const auto sec = [](const timeval& t) {
      return static_cast<double>(t.tv_sec) +
             static_cast<double>(t.tv_usec) / 1e6;
    };
    return CpuTime{Now(),
                   {(v[0] + v[1]) / hz, v[2] / hz, (v[5] + v[6]) / hz,
                    sec(u.ru_utime) + sec(u.ru_stime)}};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::optional<CpuCores> CoresBetween(const std::optional<CpuTime>& a,
                                     const std::optional<CpuTime>& b) {
  if (!a || !b || b->at <= a->at) {
    return std::nullopt;
  }
  const double seconds = b->at - a->at;
  return CpuCores{(b->used.user - a->used.user) / seconds,
                  (b->used.kernel - a->used.kernel) / seconds,
                  (b->used.interrupts - a->used.interrupts) / seconds,
                  (b->used.process - a->used.process) / seconds};
}

// `time` is called again and again, because it can change when the phase is
// cancelled.
template <typename Time>
void SleepUntil(Time time) {
  for (double left = time() - Now(); left > 0; left = time() - Now()) {
    usleep(static_cast<useconds_t>(std::clamp(left * 1e6, 1.0, 50000.0)));
  }
}

// Deletes objects of the benchmark
class DeleteSource : public Source {
 public:
  // of the object with this number, from 0 to count - 1
  using Name = std::function<BenchSource::Version(size_t number)>;
  DeleteSource(const std::string& bucket, size_t count, Name name)
      : bucket_(bucket), count_(count), name_(std::move(name)) {}

  bool UsesBuffers() const override { return false; }

  bool Next(Task& t, char*) override {
    const size_t n = next_++;
    if (n >= count_) {
      return false;
    }
    t.req.method = "DELETE";
    t.req.bucket = bucket_;
    const BenchSource::Version object = name_(n);
    t.req.key = object.key;
    if (!object.id.empty()) {
      t.req.query = {{"versionId", object.id}};
    }
    return true;
  }

  FinishAction Finish(Task& t, const S3Response& r, char*) override {
    if (const std::string problem = KeptVersionProblem(r);
        t.req.query.empty() && !problem.empty()) {
      Failed(problem);
    }
    return FinishAction::kComplete;
  }

  // the others still have to go
  bool Tolerate(const Task&, const S3Response& r,
                const std::string& problem) override {
    if (r.status != 404) {  // it is gone already
      Failed(problem);
    }
    return true;
  }

  size_t count() const { return count_; }
  // Not before the run is over
  size_t failures() const { return failures_; }
  const std::string& first_problem() const { return first_problem_; }

 private:
  void Failed(const std::string& problem) {
    const std::lock_guard lock(mutex_);
    if (failures_++ == 0) {
      first_problem_ = problem;
    }
  }

  const std::string bucket_;
  const size_t count_;
  const Name name_;
  std::atomic<size_t> next_{0};
  std::mutex mutex_;
  size_t failures_ = 0;  // guarded by mutex_, like the next one
  std::string first_problem_;
};

// Runs also after Ctrl-C. Returns what went wrong. `names` tells the user where
// the objects are.
std::string RunDeletes(Engine& engine, DeleteSource& source,
                       const std::string& names) {
  try {
    engine.CleanUp(source, kCleanupSeconds);
  } catch (const std::exception& e) {
    return StrFormat("could not delete all of the %zu", source.count()) +
           names + e.what();
  }
  if (source.failures()) {
    return StrFormat("could not delete %zu of %zu", source.failures(),
                     source.count()) +
           names + source.first_problem();
  }
  return "";
}

// Deletes every object that the benchmark may have written. Returns what went
// wrong.
std::string DeleteObjects(Engine& engine, const BenchSource& bench,
                          const S3Url& url) {
  const std::string names = " objects whose names start with s3://" +
                            url.bucket + "/" + bench.prefix() + ": ";
  if (const auto& versions = bench.versions(); !versions.empty()) {
    DeleteSource source(url.bucket, versions.size(),
                        [&](size_t n) { return versions[n]; });
    const std::string problem = RunDeletes(engine, source, names);
    // Without its ID, nobody can delete a version, except by deleting versions
    // of which nobody knows whose they are.
    const size_t unknown = bench.unknown_versions();
    if (unknown == 0) {
      return problem;
    }
    return problem + (problem.empty() ? "" : "; and ") +
           StrFormat("up to %zu more versions may be left of", unknown) +
           names + "the server didn't say which ones these uploads created";
  }

  DeleteSource all(url.bucket, bench.attempted(), [&](size_t n) {
    return BenchSource::Version{bench.KeyOf(n), ""};
  });
  const std::string problem = RunDeletes(engine, all, names);
  const std::vector<size_t>& in_doubt = bench.in_doubt();
  if (in_doubt.empty()) {
    return problem;
  }
  const double later = Now() + kLateUpload;
  SleepUntil([later] { return later; });
  DeleteSource late(url.bucket, in_doubt.size(), [&](size_t n) {
    return BenchSource::Version{bench.KeyOf(in_doubt[n]), ""};
  });
  return FirstNonEmpty({problem, RunDeletes(engine, late, names)});
}

PhaseResult RunPhase(const Options& opt, const Session& s, Engine& engine,
                     BenchSource& source, Transport transport, bool put) {
  PhaseResult result;
  result.name = std::string(NameOf(transport)) + (put ? " PUT" : " GET");
  result.seconds = opt.duration;
  printf("%s for %.0f s...\n", result.name.c_str(), opt.duration);
  fflush(stdout);

  engine.SetTransport(transport);
  source.StartPhase(put, kWarmup, opt.duration);
  std::optional<CpuTime> at_start, at_deadline;
  std::jthread sampler = StartThread([&] {
    SleepUntil([&] { return source.start_time(); });
    at_start = ReadCpuTime();
    SleepUntil([&] { return source.deadline(); });
    at_deadline = ReadCpuTime();
  });
  RunStats stats;
  try {
    stats = RunTransfer(opt, s, engine, source, nullptr,
                        "this phase, with its warm-up and its end");
  } catch (...) {
    source.Cancel();  // otherwise the sampler goes on until the deadline
    throw;
  }
  sampler.join();
  PrintRetries(stats.retries);
  result.counts = source.Counts();
  result.cpu = CoresBetween(at_start, at_deadline);
  result.retries = stats.retries.retries;
  return result;
}

std::vector<PhaseResult> RunPhases(const Options& opt, const Session& s,
                                   Engine& engine, BenchSource& source) {
  std::vector<PhaseResult> results;
  for (const Transport transport : {Transport::kRdma, Transport::kTcp}) {
    if (!opt.compare && transport != opt.transport) {
      continue;
    }
    for (const bool put : {true, false}) {
      results.push_back(RunPhase(opt, s, engine, source, transport, put));
    }
  }
  return results;
}

void PrintBenchSetup(const Options& opt, const Session& s, const Engine& engine,
                     double seconds) {
  const BufferPlan& plan = engine.buffers();
  printf(
      "Endpoint: %zu path%s to the server, %d threads x %d requests, %s per "
      "request\n",
      s.s3.paths.size(), s.s3.paths.size() == 1 ? "" : "s", plan.threads,
      plan.concurrency, HumanBytes(opt.part_size).c_str());
  fputs(s.About().c_str(), stdout);
  printf(
      "Setup took %.2f s: %zu request slots, each with a connection and a "
      "%sbuffer (%s%s)\n",
      seconds, plan.slots(), s.rdma ? "registered " : "",
      HumanBytes(plan.Bytes()).c_str(),
      engine.HasHugePages() ? ", huge pages" : "");
  PrintLimit(plan);
}

}  // namespace

int RunBench(const Options& opt) {
  const S3Url url = ParseS3Prefix(opt.args[0]);
  const double t0 = Now();
  const Session s(opt);
  BenchSource::Setup setup;
  FillRandom(&setup.seed, sizeof(setup.seed));
  RequireUnversionedBucket(*ControlConnection(s), url.bucket,
                           BenchSource::PrefixOf(url, setup.seed));
  EngineConfig cfg;
  cfg.buffers = s.Plan(opt, opt.part_size);
  cfg.verbose = opt.verbose;
  Engine engine(s.s3, cfg, s.rdma.get());
  engine.OpenConnections(url.bucket);
  PrintBenchSetup(opt, s, engine, Now() - t0);

  // Enough objects that no two requests share one, and at least 16 GiB so that
  // it isn't one hot spot
  setup.capacity =
      std::max<size_t>(engine.slots() * 2, 16384 * kMib / opt.part_size);
  setup.object_size = opt.part_size;
  setup.slots = engine.slots();
  BenchSource source(url, setup);
  engine.FillBuffers();

  std::vector<PhaseResult> results;
  std::exception_ptr failure;
  try {
    results = RunPhases(opt, s, engine, source);
  } catch (...) {
    failure = std::current_exception();
  }
  const std::string left_over = DeleteObjects(engine, source, url);
  if (failure) {
    if (!left_over.empty()) {
      fprintf(stderr, "verbs3: %s\n", left_over.c_str());
    }
    std::rethrow_exception(failure);
  }

  fputs(ResultTable(results).c_str(), stdout);
  if (s.s3.endpoints[0].tls) {
    printf(
        "\nThe endpoint is HTTPS: the TCP payload was encrypted on the wire, "
        "the RDMA payload was not.\n");
  }
  if (!left_over.empty()) {
    throw Error(left_over);
  }
  return interrupted ? 130 : 0;  // while deleting, which went on
}

}  // namespace verbs3
