// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// What a download asks for, and whether that is what the server sent. Whether
// all of the bytes arrived is another question, see PayloadProblem() in
// answer.h.
#ifndef VERBS3_RANGE_H_
#define VERBS3_RANGE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "protocol.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "util.h"

namespace verbs3 {

// A part of one version of an object, for downloads in several requests.
struct ObjectRange {
  uint64_t first = 0;
  uint64_t size = 0;
  uint64_t object_size = 0;
  // The ETag of that version.
  std::string etag;
};

// Returns the headers that ask for the range, and for an error if the object
// has another version by now.
NamedTexts RangeHeaders(const ObjectRange& range);

// Looks at the response to a request with RangeHeaders(), whose payload moved
// with this transport. Returns an empty string if the server says that it sent
// this range. Otherwise returns the reason, for the user.
std::string RangeProblem(const ObjectRange& range, const S3Response& response,
                         Transport transport);
// Does the same for the response to a request for a whole object. `object` is
// what the server said about it before.
std::string WholeDownloadProblem(const ObjectInfo& object,
                                 const S3Response& response,
                                 Transport transport);

// Returns true if this value of an ETag header, together with If-Match, pins
// one version of an object. It must be exactly one strong entity tag. A server
// never matches a weak one, and "*" matches every version.
bool IdentifiesVersion(std::string_view etag);

// What a Content-Range header says. Both ends belong to the range.
struct ContentRange {
  uint64_t first = 0;
  uint64_t last = 0;
  // The size of the object.
  uint64_t total = 0;

  friend bool operator==(const ContentRange&, const ContentRange&) = default;
};

// Reads the value of a Content-Range header, "bytes 0-99/1000". Returns nothing
// if any of it is missing, unknown or impossible.
std::optional<ContentRange> ParseContentRange(std::string_view text);

}  // namespace verbs3

#endif  // VERBS3_RANGE_H_
