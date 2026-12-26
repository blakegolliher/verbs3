// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "check.h"

#include <cstddef>
#include <cstdio>
#include <string>

#include "cancel.h"
#include "check_object.h"
#include "endpoint.h"
#include "exit_code.h"
#include "options.h"
#include "path_check.h"
#include "s3_config.h"
#include "s3_url.h"
#include "scratch.h"
#include "session.h"
#include "transfer.h"
#include "util.h"

namespace verbs3 {
namespace {

// How many paths had which problem.
struct Summary {
  // All that were tested.
  size_t paths = 0;
  size_t failed = 0;
  // Everything worked, but the NIC doesn't count its data.
  size_t unconfirmed = 0;
  // The test object couldn't be deleted.
  size_t objects_left = 0;
};

// Prints which path the next lines are about.
void PrintPath(const Session& session, size_t index) {
  const S3Config& s3 = session.s3();
  const Path& path = s3.paths[index];
  const Endpoint& endpoint = s3.endpoints[path.endpoint];
  std::printf("\nPath %zu of %zu: %s://%s at %s, through %s\n", index + 1,
              s3.paths.size(), endpoint.tls ? "https" : "http",
              endpoint.Authority().c_str(), path.ip.c_str(),
              session.nics()[path.nic].ibdev.c_str());
}

// Prints the verdict about all paths.
void PrintSummary(const Summary& summary) {
  std::string scope;
  if (summary.failed > 0) {
    if (summary.failed < summary.paths) {
      scope = StrFormat(" on %zu of %zu paths", summary.failed, summary.paths);
    }
    std::printf("\nRDMA is NOT working%s.\n", scope.c_str());
  } else {
    if (summary.paths > 1) {
      scope = StrFormat(" on all %zu paths", summary.paths);
    }
    std::printf("\nRDMA works in both directions%s.%s\n", scope.c_str(),
                summary.unconfirmed > 0
                    ? " All data arrived, but there are no NIC counters that "
                      "confirm how."
                    : "");
  }
  if (summary.objects_left > 0) {
    std::printf("%zu test object%s could not be deleted, see above.\n",
                summary.objects_left, summary.objects_left == 1 ? "" : "s");
  }
}

}  // namespace

int RunCheck(const Options& options) {
  const S3Url url = ParseS3Prefix(options.arguments[0]);
  const Session session(options);
  std::fputs(session.About().c_str(), stdout);
  RequireUnversionedBucket(*OpenControlConnection(session), url.bucket,
                           url.key + kCheckKeyStart);

  CheckTarget target;
  target.s3 = &session.s3();
  target.nics = &session.nics();
  target.rdma = session.rdma();
  target.parent = url;
  target.sysfs = options.sysfs;
  Summary summary;
  summary.paths = session.s3().paths.size();
  for (size_t i = 0; i < summary.paths; ++i) {
    ThrowIfInterrupted();
    PrintPath(session, i);
    const CheckResult result = CheckPath(target, i);
    summary.failed += result.failed > 0 ? 1 : 0;
    summary.unconfirmed += result.unconfirmed > 0 ? 1 : 0;
    summary.objects_left += result.object_left ? 1 : 0;
  }
  PrintSummary(summary);
  // The last path may just have been complete.
  ThrowIfInterrupted();
  return summary.failed > 0 || summary.objects_left > 0 ? kFailureExitCode : 0;
}

}  // namespace verbs3
