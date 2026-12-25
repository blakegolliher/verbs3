// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#ifndef VERBS3_RANGE_H_
#define VERBS3_RANGE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "s3.h"

namespace verbs3 {

// A part of one version of an object, for downloads in several requests
struct ObjectRange {
  uint64_t first = 0, size = 0;
  uint64_t object_size = 0;
  std::string etag;  // of that version
};

// Asks for the range, and for an error if the object has another version by now
StringPairs RangeHeaders(const ObjectRange& range);

// Empty if the server states that it sent exactly this range of this version,
// otherwise the reason, for the user. Whether all of the bytes arrived is
// another question, see PayloadProblem().
std::string RangeProblem(const ObjectRange& range, const S3Response& r,
                         bool rdma);

// False for an empty or a weak ETag: If-Match never accepts a weak one, because
// it can stand for different bytes.
bool IdentifiesVersion(const std::string& etag);

struct ContentRange {
  uint64_t first = 0, last = 0, total = 0;
  bool operator==(const ContentRange&) const = default;
};
// The value of a Content-Range header, "bytes 0-99/1000". Empty if anything is
// missing, unknown or impossible.
std::optional<ContentRange> ParseContentRange(std::string_view s);

}  // namespace verbs3

#endif  // VERBS3_RANGE_H_
