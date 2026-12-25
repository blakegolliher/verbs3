// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "ops.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "cancel.h"
#include "protocol.h"
#include "util.h"
#include "xml.h"

namespace verbs3 {

static constexpr int kAttempts = 4;

static bool IsTransient(const std::string& code) {
  return code == "InternalError" || code == "RequestTimeout" ||
         code == "ServiceUnavailable" || code == "SlowDown";
}

Answer Classify(const S3Response& r) {
  if (r.HttpSucceeded()) {
    return Answer::kSuccess;
  }
  if (!r.sent) {
    // If there is no connection from this address, that won't change.
    return r.curl == CURLE_INTERFACE_FAILED ? Answer::kPermanentError
                                            : Answer::kTransientError;
  }
  // 502 and 504 come from a gateway that got no answer from the server behind
  // it
  if (r.curl != CURLE_OK || r.status == 0 || r.status == 502 ||
      r.status == 504) {
    return Answer::kUnclear;
  }
  if (r.status == 408 || r.status == 429 || r.status == 500 ||
      r.status == 503) {
    return Answer::kTransientError;
  }
  const auto stated = ParseServerError(r.body);
  return stated && IsTransient(stated->code) ? Answer::kTransientError
                                             : Answer::kPermanentError;
}

bool Retryable(const S3Response& r, bool rdma) {
  const RdmaReply reply = ClassifyReply(r.Header("x-amz-rdma-reply"));
  if (r.curl == CURLE_INTERFACE_FAILED) {
    return false;
  }
  // cancelled, or a body we didn't ask for
  if (r.curl == CURLE_ABORTED_BY_CALLBACK || r.curl == CURLE_WRITE_ERROR) {
    return false;
  }
  if (rdma && (reply == RdmaReply::kDeclined ||
               (reply == RdmaReply::kAbsent && r.status / 100 == 2))) {
    return false;
  }
  // also after a success: then the payload was incomplete
  return Classify(r) != Answer::kPermanentError;
}

namespace {

// A control request after its last attempt
struct Operation {
  Answer answer = Answer::kUnclear;
  std::string error;    // for the user, empty after a success
  S3Response response;  // of the last attempt
  XmlElement document;  // the root of the answer, if one was expected
  int attempts = 0;     // 0: cancelled before the first one
  // an attempt, not only the last one, got no answer that makes sense
  bool unclear = false;
};

}  // namespace

// Sets answer, error and document. This is the only place that decides whether
// a control request succeeded.
static void Judge(Operation& op, const std::string& expected_root) {
  op.answer = Classify(op.response);
  op.error = op.response.ErrorText();
  if (op.answer != Answer::kSuccess || expected_root.empty()) {
    return;
  }
  if (auto root = ParseXml(op.response.body);
      root && root->name == expected_root) {
    op.document = std::move(*root);
  } else if (const auto stated = ParseServerError(op.response.body)) {
    // S3 may notice it only after sending the status
    op.answer = IsTransient(stated->code) ? Answer::kTransientError
                                          : Answer::kPermanentError;
    op.error = stated->Text();
  } else {
    op.answer = Answer::kUnclear;
    op.error = "the server's answer is not a " + expected_root;
  }
}

static std::string Where(const std::string& bucket, const std::string& key) {
  return "s3://" + bucket + "/" + key;
}

// S3 answers with the name of the bucket behind an access point, never with the
// alias that was asked for. No bucket can have such a name:
// https://docs.aws.amazon.com/AmazonS3/latest/userguide/bucketnamingrules.html
static bool IsAccessPoint(const std::string& bucket) {
  static constexpr std::string_view kReservedEndings[] = {
      "-s3alias", "--op-s3", "--ol-s3", "--xa-s3", ".mrap"};
  return std::any_of(
      std::begin(kReservedEndings), std::end(kReservedEndings),
      [&](std::string_view ending) { return bucket.ends_with(ending); });
}

// Returns what else than `expected` the elements with this name contain, or
// nothing. Not every server sends them, so they may be missing. Spaces matter,
// because they can be a part of a key.
static std::optional<std::string> Contradiction(const XmlElement& answer,
                                                std::string_view element,
                                                const std::string& expected) {
  for (const XmlElement& child : answer.children) {
    if (child.name == element && child.text != expected) {
      return child.text;
    }
  }
  return std::nullopt;
}

// Sends the request until the answer is clear, but not too often. If the answer
// to a success is a document, its root element must be `expected_root`.
static Operation Perform(S3Conn& c, const S3Request& req,
                         const std::string& expected_root = "") {
  Operation op;
  op.error = "cancelled";
  while (!c.Cancelled()) {
    op.response = c.Run(req);
    op.attempts++;
    Judge(op, expected_root);
    if (op.answer == Answer::kUnclear) {
      op.unclear = true;
    }
    const bool again =
        op.answer == Answer::kTransientError || op.answer == Answer::kUnclear;
    if (!again || op.attempts == kAttempts || c.Cancelled()) {
      break;
    }
    if (c.verbose()) {
      fprintf(stderr, "retrying %s %s: %s\n", req.method.c_str(),
              Where(req.bucket, req.key).c_str(), op.error.c_str());
    }
    c.Pause(RetryDelay(op.attempts));
  }
  return op;
}

// For operations that change nothing, so it doesn't matter how far they got
static void ThrowIfCancelled(const S3Conn& c, const Operation& op) {
  if (op.answer != Answer::kSuccess && c.Cancelled()) {
    throw Interrupted();
  }
}

static S3Request MakeRequest(const char* method, const std::string& bucket,
                             const std::string& key) {
  S3Request r;
  r.method = method;
  r.bucket = bucket;
  r.key = key;
  return r;
}

std::optional<ObjectInfo> HeadObject(S3Conn& c, const std::string& bucket,
                                     const std::string& key) {
  const Operation op = Perform(c, MakeRequest("HEAD", bucket, key));
  if (op.response.status == 404) {
    return {};
  }
  ThrowIfCancelled(c, op);
  if (op.answer != Answer::kSuccess) {
    throw Error("HEAD " + Where(bucket, key) + ": " + op.error);
  }
  const std::string length = op.response.Header("content-length");
  const auto size = ParseByteCount(length);
  if (!size) {
    throw Error("HEAD " + Where(bucket, key) +
                ": the server didn't say how long the object is, its "
                "Content-Length is " +
                (length.empty() ? "missing" : "'" + length + "'"));
  }
  ObjectInfo o;
  o.size = *size;
  o.etag = op.response.Header("etag");
  return o;
}

static std::string UrlDecode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '%') {
      out += s[i] == '+' ? ' ' : s[i];
      continue;
    }
    const std::string digits = s.substr(i + 1, 2);
    unsigned value = 0;
    const char* const end = digits.data() + digits.size();
    if (digits.size() != 2 ||
        std::from_chars(digits.data(), end, value, 16).ptr != end) {
      throw Error("the name '" + s + "' is not encoded correctly");
    }
    out += static_cast<char>(value);
    i += 2;
  }
  return out;
}

// Reads a number of exactly this many digits. Returns -1 if it isn't one.
static int FixedNumber(std::string_view text, size_t position, size_t digits) {
  int value = 0;
  for (const char c : text.substr(position, digits)) {
    if (c < '0' || c > '9') {
      return -1;
    }
    value = 10 * value + (c - '0');
  }
  return value;
}

// Reads a time such as 2026-12-31T23:59:59.000Z. Returns nothing if any of it
// is missing or impossible: another date in the place of February 31 could
// make sync skip a file. Ignores the fraction of the second, but only if there
// is one.
static std::optional<time_t> ParseTime(std::string_view text) {
  constexpr std::string_view kForm = "dddd-dd-ddTdd:dd:dd";
  if (text.size() <= kForm.size() || !text.ends_with('Z')) {
    return std::nullopt;
  }
  for (size_t i = 0; i < kForm.size(); ++i) {
    if (kForm[i] != 'd' && kForm[i] != text[i]) {
      return std::nullopt;
    }
  }
  const std::string_view fraction =
      text.substr(kForm.size(), text.size() - kForm.size() - 1);
  if (!fraction.empty() &&
      (fraction.size() < 2 || fraction[0] != '.' ||
       fraction.find_first_not_of("0123456789", 1) != std::string_view::npos)) {
    return std::nullopt;
  }
  const int year = FixedNumber(text, 0, 4);
  const int month = FixedNumber(text, 5, 2);
  const int day = FixedNumber(text, 8, 2);
  const int hour = FixedNumber(text, 11, 2);
  const int minute = FixedNumber(text, 14, 2);
  const int second = FixedNumber(text, 17, 2);
  if (year < 0 || month < 0 || day < 0 || hour < 0 || hour > 23 || minute < 0 ||
      minute > 59 || second < 0 || second > 59) {
    return std::nullopt;
  }
  const std::chrono::year_month_day date{
      std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
      std::chrono::day(static_cast<unsigned>(day))};
  if (!date.ok()) {
    return std::nullopt;
  }
  return std::chrono::system_clock::to_time_t(
      std::chrono::sys_days(date) + std::chrono::hours(hour) +
      std::chrono::minutes(minute) + std::chrono::seconds(second));
}

static ListedObject ParseListedObject(const XmlElement& item, bool encoded) {
  const XmlElement* const name = item.Child("Key");
  // The text is not trimmed: a key may consist of spaces
  if (!name || name->text.empty()) {
    throw Error("there is an object without a name");
  }
  ListedObject o;
  o.key = encoded ? UrlDecode(name->text) : name->text;
  const std::string stated = item.Child("Size") ? item.Child("Size")->text : "";
  const auto size = ParseByteCount(stated);
  if (!size) {
    throw Error("the size of " + o.key + " is '" + stated + "'");
  }
  const std::string stated_time = item.Value("LastModified");
  const std::optional<time_t> modified = ParseTime(stated_time);
  if (!modified) {
    throw Error("the date of " + o.key + " is '" + stated_time + "'");
  }
  o.size = *size;
  o.modified = *modified;
  return o;
}

ListingPage ParseListingPage(const XmlElement& root) {
  ListingPage page;
  const bool encoded = root.Value("EncodingType") == "url";
  for (const XmlElement& item : root.children) {
    if (item.name == "Contents") {
      page.objects.push_back(ParseListedObject(item, encoded));
    }
  }
  const std::string more = root.Value("IsTruncated");
  if (more != "true" && more != "false") {
    throw Error("the server doesn't say whether there are more objects");
  }
  if (more == "true") {
    page.next = root.Value("NextContinuationToken");
    if (page.next.empty()) {
      throw Error(
          "there are more objects, but the server doesn't say how to get them");
    }
  }
  return page;
}

void ListObjects(S3Conn& c, const std::string& bucket,
                 const std::string& prefix,
                 const std::function<void(const ListedObject&)>& visit) {
  const std::string failure = "cannot list " + Where(bucket, prefix) + ": ";
  // of all pages, so that a list that never ends is noticed
  std::set<std::string> tokens;
  ListingPage page;
  do {
    S3Request req = MakeRequest("GET", bucket, "");
    req.max_body = 64 * 1024 * 1024;
    req.query = {
        {"list-type", "2"}, {"prefix", prefix}, {"encoding-type", "url"}};
    if (!page.next.empty()) {
      req.query.push_back({"continuation-token", page.next});
    }
    const Operation op = Perform(c, req, "ListBucketResult");
    ThrowIfCancelled(c, op);
    if (op.answer != Answer::kSuccess) {
      throw Error(failure + op.error);
    }
    if (const std::optional<std::string> other =
            Contradiction(op.document, "Name", bucket);
        other && !IsAccessPoint(bucket)) {
      throw Error(failure + "the server listed the bucket '" + *other +
                  "' instead");
    }
    try {
      page = ParseListingPage(op.document);
    } catch (const Error& e) {
      throw Error(failure + e.what());
    }
    if (!page.next.empty() && !tokens.insert(page.next).second) {
      throw Error(failure + "the server wants to send the same page again");
    }
    for (const ListedObject& object : page.objects) {
      visit(object);
    }
  } while (!page.next.empty());
}

VersioningStatus GetVersioningStatus(S3Conn& c, const std::string& bucket) {
  S3Request req = MakeRequest("GET", bucket, "");
  req.query = {{"versioning", ""}};
  const Operation op = Perform(c, req, "VersioningConfiguration");
  ThrowIfCancelled(c, op);
  if (op.answer != Answer::kSuccess) {
    return {false, op.error};
  }
  // there is none if it was never enabled
  const std::string status = op.document.Value("Status");
  const bool known =
      status.empty() || status == "Enabled" || status == "Suspended";
  return {known, known ? status : "the server says '" + status + "'"};
}

std::string KeptVersionProblem(const S3Response& deletion) {
  const bool kept = deletion.Header("x-amz-delete-marker") == "true" ||
                    !deletion.Header("x-amz-version-id").empty();
  return kept ? "the bucket keeps old versions of its objects, so the data can "
                "still be there"
              : "";
}

std::string DeleteObject(S3Conn& c, const std::string& bucket,
                         const std::string& key, const std::string& version) {
  S3Request req = MakeRequest("DELETE", bucket, key);
  if (!version.empty()) {
    req.query = {{"versionId", version}};
  }
  const Operation op = Perform(c, req);
  if (op.answer != Answer::kSuccess && op.response.status != 404) {
    return op.error;
  }
  return version.empty() ? KeptVersionProblem(op.response) : "";
}

std::string CreateUpload(S3Conn& c, const std::string& bucket,
                         const std::string& key) {
  S3Request req = MakeRequest("POST", bucket, key);
  req.query = {{"uploads", ""}};
  const Operation op = Perform(c, req, "InitiateMultipartUploadResult");
  if (op.unclear) {
    // We never learned its ID, so we can't abort it
    fprintf(stderr,
            "verbs3: a request to start a multipart upload of %s got no "
            "answer. An empty unfinished upload may be left in the bucket.\n",
            Where(bucket, key).c_str());
  }
  const std::string id = op.document.Value("UploadId");
  if (op.answer != Answer::kSuccess || id.empty()) {
    throw Error(
        "cannot start a multipart upload of " + Where(bucket, key) + ": " +
        (op.error.empty() ? "the server's answer has no upload ID" : op.error));
  }
  return id;
}

// Errors that rule out that an earlier attempt completed the upload: it still
// exists, with parts that don't fit.
static bool ProvesIncomplete(const Operation& op) {
  const auto stated = ParseServerError(op.response.body);
  return stated &&
         (stated->code == "InvalidPart" || stated->code == "InvalidPartOrder" ||
          stated->code == "EntityTooSmall");
}

void CompleteUpload(S3Conn& c, const std::string& bucket,
                    const std::string& key, const std::string& id,
                    const std::vector<std::string>& etags) {
  std::string xml =
      "<CompleteMultipartUpload "
      "xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
  for (size_t i = 0; i < etags.size(); i++) {
    xml += "<Part><PartNumber>" + std::to_string(i + 1) +
           "</PartNumber><ETag>" + XmlEscape(etags[i]) + "</ETag></Part>";
  }
  xml += "</CompleteMultipartUpload>";
  S3Request req = MakeRequest("POST", bucket, key);
  req.query = {{"uploadId", id}};
  req.payload = HttpUpload{xml.data(), xml.size()};
  const Operation op = Perform(c, req, "CompleteMultipartUploadResult");
  std::string doubt;
  if (op.answer == Answer::kSuccess) {
    // An answer about something else, say from a confused proxy, says nothing
    // about this object. An older one with the same name and size may still be
    // there.
    std::optional<std::string> other = Contradiction(op.document, "Key", key);
    if (!other && !IsAccessPoint(bucket)) {
      other = Contradiction(op.document, "Bucket", bucket);
    }
    if (!other) {
      return;
    }
    doubt = "the server's answer is about '" + *other + "' instead";
  } else {
    // The upload is gone, and that can be the work of an earlier attempt. An
    // object with this name proves nothing: it can be older, even if it has the
    // same size.
    const bool gone_after_retry = op.response.status == 404 && op.attempts > 1;
    if (!gone_after_retry && (!op.unclear || ProvesIncomplete(op))) {
      throw Error("cannot complete the multipart upload of " +
                  Where(bucket, key) + ": " + op.error);
    }
    doubt = op.error;
  }
  throw OutcomeUnknown("it is unknown whether the multipart upload of " +
                       Where(bucket, key) + " was completed: " + doubt +
                       ". Check the object before you use it or upload it "
                       "again. The upload ID is " +
                       id);
}

bool AbortUpload(S3Conn& c, const std::string& bucket, const std::string& key,
                 const std::string& id) {
  // A part that was in flight can still land after the abort, so check and
  // abort again if needed.
  for (int i = 0; i < 10 && !c.Cancelled(); i++) {
    S3Request req = MakeRequest("DELETE", bucket, key);
    req.query = {{"uploadId", id}};
    const Operation abort = Perform(c, req);
    const bool accepted =
        abort.answer == Answer::kSuccess || abort.response.status == 404;
    req.method = "GET";  // ListParts
    const long found = Perform(c, req).response.status;
    // Looking needs a permission of its own. Without it, a second abort has to
    // be enough.
    if (found == 404 || (found == 403 && accepted && i > 0)) {
      return true;
    }
    c.Pause(0.2);
  }
  return false;
}

}  // namespace verbs3
