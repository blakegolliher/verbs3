// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "range.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "protocol.h"
#include "s3_message.h"
#include "s3_operations.h"
#include "signing.h"
#include "util.h"

namespace verbs3 {
namespace {

constexpr char kObjectChanged[] =
    "the object changed while it was being downloaded";

// Returns "first-last", without the unit.
std::string Interval(const ObjectRange& range) {
  return std::to_string(range.first) + "-" +
         std::to_string(range.first + range.size - 1);
}

// Returns whether the character can be inside of the quotes of an entity tag,
// according to RFC 9110, section 8.8.3. So a list of tags isn't one tag, but a
// tag can contain a comma.
bool IsEtagCharacter(char character) {
  const auto byte = static_cast<unsigned char>(character);
  return byte > ' ' && byte != '"' && byte != 0x7f;
}

}  // namespace

StringPairs RangeHeaders(const ObjectRange& range) {
  return {{"Range", "bytes=" + Interval(range)}, {"If-Match", range.etag}};
}

bool IdentifiesVersion(std::string_view etag) {
  if (etag.size() < 3 || !etag.starts_with('"') || !etag.ends_with('"')) {
    return false;  // "" is a valid tag, but it says nothing.
  }
  const std::string_view opaque = etag.substr(1, etag.size() - 2);
  return std::all_of(opaque.begin(), opaque.end(), IsEtagCharacter);
}

bool operator==(const ContentRange& a, const ContentRange& b) {
  return a.first == b.first && a.last == b.last && a.total == b.total;
}

std::optional<ContentRange> ParseContentRange(std::string_view text) {
  constexpr std::string_view kUnit = "bytes ";
  const size_t dash = text.find('-');
  const size_t slash = text.find('/');
  if (!text.starts_with(kUnit) || dash == std::string_view::npos ||
      slash == std::string_view::npos || dash > slash) {
    return std::nullopt;
  }
  const std::optional<uint64_t> first =
      ParseByteCount(text.substr(kUnit.size(), dash - kUnit.size()));
  const std::optional<uint64_t> last =
      ParseByteCount(text.substr(dash + 1, slash - dash - 1));
  const std::optional<uint64_t> total = ParseByteCount(text.substr(slash + 1));
  if (!first || !last || !total || *first > *last || *last >= *total) {
    return std::nullopt;
  }
  return ContentRange{.first = *first, .last = *last, .total = *total};
}

std::string RangeProblem(const ObjectRange& range, const S3Response& response,
                         Transport transport) {
  const std::string etag = response.Header("etag");
  if (!etag.empty() && etag != range.etag) {
    return kObjectChanged;
  }
  // With RDMA, the status describes the empty HTTP body. The published
  // descriptions of the protocol don't say which one a range gets.
  if (transport == Transport::kTcp && response.status != 206) {
    return "the server ignored the range, it answered HTTP " +
           std::to_string(response.status) + " instead of 206";
  }
  const std::string sent = response.Header("content-range");
  if (sent.empty()) {
    return "the server didn't say which range it sent";
  }
  const ContentRange expected = {.first = range.first,
                                 .last = range.first + range.size - 1,
                                 .total = range.object_size};
  if (ParseContentRange(sent) != expected) {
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

std::string WholeProblem(const ObjectInfo& object, const S3Response& response,
                         Transport transport) {
  // One response is always one version. This only matters because the size of
  // that version was looked up before.
  const std::string etag = response.Header("etag");
  if (!etag.empty() && !object.etag.empty() && etag != object.etag) {
    return kObjectChanged;
  }
  const std::string sent = response.Header("content-range");
  if (transport == Transport::kTcp) {
    if (response.status != 200) {
      return "the server should have sent the whole object, but it answered "
             "HTTP " +
             std::to_string(response.status) + " instead of 200";
    }
    if (!sent.empty()) {
      return "the server should have sent the whole object, but it says that "
             "it sent the range '" +
             sent + "'";
    }
    return "";
  }
  // With RDMA, the status describes the empty HTTP body here, too, and so may
  // the range. But it must not be the range of something else.
  const bool is_whole =
      sent.empty() ||
      (object.size > 0 &&
       ParseContentRange(sent) == ContentRange{.first = 0,
                                               .last = object.size - 1,
                                               .total = object.size});
  return is_whole ? ""
                  : "the server should have moved the whole object, but it "
                    "says that it moved the range '" +
                        sent + "'";
}

}  // namespace verbs3
