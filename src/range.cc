// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "range.h"

#include "util.h"

namespace verbs3 {

static std::string Interval(const ObjectRange& r) {
  return std::to_string(r.first) + "-" + std::to_string(r.first + r.size - 1);
}

StringPairs RangeHeaders(const ObjectRange& range) {
  return {{"Range", "bytes=" + Interval(range)}, {"If-Match", range.etag}};
}

bool IdentifiesVersion(const std::string& etag) {
  return !etag.empty() && !etag.starts_with("W/");
}

std::optional<ContentRange> ParseContentRange(std::string_view s) {
  static constexpr std::string_view kUnit = "bytes ";
  const size_t dash = s.find('-'), slash = s.find('/');
  if (!s.starts_with(kUnit) || dash == s.npos || slash == s.npos ||
      dash > slash) {
    return {};
  }
  const auto first =
      ParseByteCount(s.substr(kUnit.size(), dash - kUnit.size()));
  const auto last = ParseByteCount(s.substr(dash + 1, slash - dash - 1));
  const auto total = ParseByteCount(s.substr(slash + 1));
  if (!first || !last || !total || *first > *last || *last >= *total) {
    return {};
  }
  return ContentRange{*first, *last, *total};
}

std::string RangeProblem(const ObjectRange& range, const S3Response& r,
                         bool rdma) {
  const std::string etag = r.Header("etag"), sent = r.Header("content-range");
  if (!etag.empty() && etag != range.etag) {
    return "the object changed while it was being downloaded";
  }
  // With RDMA, the status describes the empty HTTP body. The published
  // descriptions of the protocol don't say which one a range gets.
  if (!rdma && r.status != 206) {
    return StrFormat(
        "the server ignored the range, it answered HTTP %ld instead of 206",
        r.status);
  }
  if (sent.empty()) {
    return "the server didn't say which range it sent";
  }
  if (ParseContentRange(sent) != ContentRange{range.first,
                                              range.first + range.size - 1,
                                              range.object_size}) {
    return "the server sent the wrong range: '" + sent +
           "' instead of 'bytes " + Interval(range) + "/" +
           std::to_string(range.object_size) + "'";
  }
  if (etag.empty()) {
    return "the server sent a range without an ETag, so it could belong to "
           "another version of the object";
  }
  return "";
}

}  // namespace verbs3
