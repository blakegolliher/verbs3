// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "transfer.h"

#include <fcntl.h>

#include <algorithm>
#include <cerrno>

#include "commands.h"
#include "counters.h"
#include "util.h"

namespace verbs3 {

int OpenDirect(const std::string& path, int flags, mode_t mode) {
  int fd = open(path.c_str(), flags | O_DIRECT | O_CLOEXEC, mode);
  if (fd < 0 && errno == EINVAL) {  // e.g. tmpfs
    fd = open(path.c_str(), flags | O_CLOEXEC, mode);
  }
  if (fd < 0) {
    ThrowSystemError(errno, "cannot open " + path);
  }
  return fd;
}

void Add(Totals& t, uint64_t file_size, uint64_t part_size) {
  t.bytes += file_size;
  t.parts += PartCount(file_size, part_size);
  t.largest = std::max(t.largest, file_size);
}

uint64_t ChoosePartSize(const Options& opt, uint64_t largest) {
  const uint64_t part = PartSizeFor(opt.part_size, largest);
  if (part > RoundUp(opt.part_size, kDiskBlock)) {
    printf(
        "Part size raised to %s, because S3 allows at most 10,000 parts per "
        "object.\n",
        HumanBytes(part).c_str());
  }
  return part;
}

EngineConfig EngineConfigFor(const Options& opt, const Session& s,
                             const Totals& t, uint64_t part_size) {
  EngineConfig c;
  c.buffers = s.Plan(opt, std::min(part_size, t.largest), t.parts);
  c.verbose = opt.verbose;
  return c;
}

std::unique_ptr<S3Conn> ControlConnection(const Session& s) {
  auto c = std::make_unique<S3Conn>(s.s3, 0);
  c->CancelOn(&interrupted);
  return c;
}

RunStats RunTransfer(const Options& opt, const Session& s, Engine& engine,
                     Source& source, const Progress* progress,
                     const char* period) {
  if (!opt.verbose) {
    return engine.Run(source, progress);
  }
  const std::vector<PortCounters> before = ReadCounters(s.nics, opt.sysfs);
  RunStats stats = engine.Run(source, progress);
  fputs(SlotTimeText(stats).c_str(), stdout);
  const std::vector<PortCounters> after = ReadCounters(s.nics, opt.sysfs);
  fputs(CounterText(ChangesBetween(before, after), period).c_str(), stdout);
  return stats;
}

void PrintLimit(const BufferPlan& plan) {
  if (!plan.limit.empty()) {
    printf("Note: there are only %zu requests at a time, because %s.\n",
           plan.slots(), plan.limit.c_str());
  }
}

void PrintSetup(const Options& opt, const Session& s, const Engine& e,
                double seconds) {
  const BufferPlan& plan = e.buffers();
  if (opt.verbose) {
    fputs(s.About().c_str(), stdout);
  }
  printf(
      "Setup took %.2f s: %zu request slots, with %sbuffers for up to %s each "
      "(%s%s)\n",
      seconds, plan.slots(), s.rdma ? "registered " : "",
      HumanBytes(plan.request_size).c_str(), HumanBytes(plan.Bytes()).c_str(),
      e.HasHugePages() ? ", huge pages" : "");
  PrintLimit(plan);
}

void PrintResult(const char* verb, const RunStats& st, Transport transport,
                 size_t files) {
  if (st.bytes == 0) {  // there was nothing that RDMA could move
    printf("%s %s in %.2f s\n", verb,
           files == 1 ? "an empty file"
                      : StrFormat("%zu empty files", files).c_str(),
           st.seconds);
    return PrintRetries(st.retries);
  }
  const double rate = static_cast<double>(st.bytes) / st.seconds;
  printf("%s %s in %zu file%s in %.2f s: %.2f GB/s (%.1f Gb/s) over %s\n", verb,
         HumanBytes(st.bytes).c_str(), files, files == 1 ? "" : "s", st.seconds,
         rate / 1e9, rate * 8 / 1e9, NameOf(transport));
  PrintRetries(st.retries);
}

int RunCp(const Options& opt) {
  const bool from = opt.args[0].starts_with("s3://"),
             to = opt.args[1].starts_with("s3://");
  if (from == to) {
    throw Error("exactly one side of cp must be an s3:// URL");
  }
  return to ? UploadOne(opt, opt.args[0], ParseS3Url(opt.args[1]))
            : DownloadOne(opt, ParseS3Url(opt.args[0]), opt.args[1]);
}

}  // namespace verbs3
