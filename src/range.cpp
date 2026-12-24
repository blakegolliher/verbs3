// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "range.h"

#include "util.h"

static std::string interval(const ObjectRange& r)
{
    return std::to_string(r.first) + "-" + std::to_string(r.first + r.size - 1);
}

StringPairs rangeHeaders(const ObjectRange& range)
{
    return {{"Range", "bytes=" + interval(range)}, {"If-Match", range.etag}};
}

bool identifiesVersion(const std::string& etag)
{
    return !etag.empty() && !etag.starts_with("W/");
}

std::optional<ContentRange> parseContentRange(std::string_view s)
{
    static constexpr std::string_view UNIT = "bytes ";
    const size_t dash = s.find('-'), slash = s.find('/');
    if(!s.starts_with(UNIT) || dash == s.npos || slash == s.npos || dash > slash)
        return {};
    const auto first = parseByteCount(s.substr(UNIT.size(), dash - UNIT.size()));
    const auto last = parseByteCount(s.substr(dash + 1, slash - dash - 1));
    const auto total = parseByteCount(s.substr(slash + 1));
    if(!first || !last || !total || *first > *last || *last >= *total)
        return {};
    return ContentRange{*first, *last, *total};
}

std::string rangeProblem(const ObjectRange& range, const S3Response& r, bool rdma)
{
    const std::string etag = r.header("etag"), sent = r.header("content-range");
    if(!etag.empty() && etag != range.etag)
        return "the object changed while it was being downloaded";
    // With RDMA, the status describes the empty HTTP body. The published descriptions of the protocol don't say
    // which one a range gets.
    if(!rdma && r.status != 206)
        return strFormat("the server ignored the range, it answered HTTP %ld instead of 206", r.status);
    if(sent.empty())
        return "the server didn't say which range it sent";
    if(parseContentRange(sent) != ContentRange{range.first, range.first + range.size - 1, range.objectSize})
        return "the server sent the wrong range: '" + sent + "' instead of 'bytes " + interval(range) + "/" +
            std::to_string(range.objectSize) + "'";
    if(etag.empty())
        return "the server sent a range without an ETag, so it could belong to another version of the object";
    return "";
}
