// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "ops.h"

#include <charconv>
#include <cstring>
#include <set>
#include <utility>

#include "cancel.h"
#include "protocol.h"
#include "util.h"
#include "xml.h"

static constexpr int ATTEMPTS = 4;

static bool isTransient(const std::string& code)
{
    return code == "InternalError" || code == "RequestTimeout" || code == "ServiceUnavailable" || code == "SlowDown";
}

Answer classify(const S3Response& r)
{
    if(r.httpSucceeded())
        return Answer::kSuccess;
    if(r.curl == CURLE_INTERFACE_FAILED && r.status == 0) // no connection from this address, and that won't change
        return Answer::kPermanentError;
    // 502 and 504 come from a gateway that got no answer from the server behind it
    if(r.curl != CURLE_OK || r.status == 0 || r.status == 502 || r.status == 504)
        return Answer::kUnclear;
    if(r.status == 408 || r.status == 429 || r.status == 500 || r.status == 503)
        return Answer::kTransientError;
    const auto stated = parseServerError(r.body);
    return stated && isTransient(stated->code) ? Answer::kTransientError : Answer::kPermanentError;
}

bool retryable(const S3Response& r, bool rdma)
{
    const RdmaReply reply = classifyReply(r.header("x-amz-rdma-reply"));
    if(r.curl == CURLE_INTERFACE_FAILED)
        return false;
    if(r.curl == CURLE_ABORTED_BY_CALLBACK || r.curl == CURLE_WRITE_ERROR) // cancelled, or a body we didn't ask for
        return false;
    if(rdma && (reply == RdmaReply::Declined || (reply == RdmaReply::Absent && r.status / 100 == 2)))
        return false;
    return classify(r) != Answer::kPermanentError; // also after a success: then the payload was incomplete
}

namespace {

// A control request after its last attempt
struct Operation {
    Answer answer = Answer::kUnclear;
    std::string error;    // for the user, empty after a success
    S3Response response;  // of the last attempt
    XmlElement document;  // the root of the answer, if one was expected
    int attempts = 0;     // 0: cancelled before the first one
    bool unclear = false; // an attempt, not only the last one, got no answer that makes sense
};

} // namespace

// Sets answer, error and document. This is the only place that decides whether a control request succeeded.
static void judge(Operation& op, const std::string& expectedRoot)
{
    op.answer = classify(op.response);
    op.error = op.response.errorText();
    if(op.answer != Answer::kSuccess || expectedRoot.empty())
        return;
    if(auto root = parseXml(op.response.body); root && root->name == expectedRoot)
        op.document = std::move(*root);
    else if(const auto stated = parseServerError(op.response.body)) { // S3 may notice it only after sending the status
        op.answer = isTransient(stated->code) ? Answer::kTransientError : Answer::kPermanentError;
        op.error = stated->text();
    } else {
        op.answer = Answer::kUnclear;
        op.error = "the server's answer is not a " + expectedRoot;
    }
}

static std::string where(const std::string& bucket, const std::string& key)
{
    return "s3://" + bucket + "/" + key;
}

// Sends the request until the answer is clear, but not too often. If the answer to a success is a document, its root
// element must be `expectedRoot`.
static Operation perform(S3Conn& c, const S3Request& req, const std::string& expectedRoot = "")
{
    Operation op;
    op.error = "cancelled";
    while(!c.cancelled()) {
        op.response = c.run(req);
        op.attempts++;
        judge(op, expectedRoot);
        op.unclear |= op.answer == Answer::kUnclear;
        const bool again = op.answer == Answer::kTransientError || op.answer == Answer::kUnclear;
        if(!again || op.attempts == ATTEMPTS || c.cancelled())
            break;
        if(c.verbose())
            fprintf(stderr, "retrying %s %s: %s\n", req.method.c_str(), where(req.bucket, req.key).c_str(),
                op.error.c_str());
        c.pause(retryDelay(op.attempts));
    }
    return op;
}

// For operations that change nothing, so it doesn't matter how far they got
static void throwIfCancelled(const S3Conn& c, const Operation& op)
{
    if(op.answer != Answer::kSuccess && c.cancelled())
        throw Interrupted();
}

static S3Request makeRequest(const char* method, const std::string& bucket, const std::string& key)
{
    S3Request r;
    r.method = method;
    r.bucket = bucket;
    r.key = key;
    return r;
}

std::optional<ObjectInfo> headObject(S3Conn& c, const std::string& bucket, const std::string& key)
{
    const Operation op = perform(c, makeRequest("HEAD", bucket, key));
    if(op.response.status == 404)
        return {};
    throwIfCancelled(c, op);
    if(op.answer != Answer::kSuccess)
        throw Error("HEAD " + where(bucket, key) + ": " + op.error);
    const std::string length = op.response.header("content-length");
    const auto size = parseByteCount(length);
    if(!size)
        throw Error("HEAD " + where(bucket, key) + ": the server didn't say how long the object is, its Content-Length is " +
            (length.empty() ? "missing" : "'" + length + "'"));
    ObjectInfo o;
    o.size = *size;
    o.etag = op.response.header("etag");
    return o;
}

static std::string urlDecode(const std::string& s)
{
    std::string out;
    for(size_t i = 0; i < s.size(); i++) {
        if(s[i] != '%') {
            out += s[i] == '+' ? ' ' : s[i];
            continue;
        }
        const std::string digits = s.substr(i + 1, 2);
        unsigned value = 0;
        const char* const end = digits.data() + digits.size();
        if(digits.size() != 2 || std::from_chars(digits.data(), end, value, 16).ptr != end)
            throw Error("the name '" + s + "' is not encoded correctly");
        out += char(value);
        i += 2;
    }
    return out;
}

// Like 2026-12-31T23:59:59.000Z. Fractions of a second don't matter here.
static std::optional<time_t> parseTime(const std::string& s)
{
    tm t{};
    const char* rest = strptime(s.c_str(), "%Y-%m-%dT%H:%M:%S", &t);
    if(rest && *rest == '.')
        rest += 1 + strspn(rest + 1, "0123456789");
    if(!rest || std::string_view(rest) != "Z")
        return {};
    return timegm(&t);
}

static ListedObject parseListedObject(const XmlElement& item, bool encoded)
{
    const XmlElement* const name = item.child("Key");
    if(!name || name->text.empty()) // not trimmed: a key may consist of spaces
        throw Error("there is an object without a name");
    ListedObject o;
    o.key = encoded ? urlDecode(name->text) : name->text;
    const std::string stated = item.child("Size") ? item.child("Size")->text : "";
    const auto size = parseByteCount(stated);
    if(!size)
        throw Error("the size of " + o.key + " is '" + stated + "'");
    const auto modified = parseTime(item.value("LastModified"));
    if(!modified)
        throw Error("the date of " + o.key + " is '" + item.value("LastModified") + "'");
    o.size = *size;
    o.modified = *modified;
    return o;
}

ListingPage parseListingPage(const XmlElement& root)
{
    ListingPage page;
    const bool encoded = root.value("EncodingType") == "url";
    for(const XmlElement& item : root.children)
        if(item.name == "Contents")
            page.objects.push_back(parseListedObject(item, encoded));
    const std::string more = root.value("IsTruncated");
    if(more != "true" && more != "false")
        throw Error("the server doesn't say whether there are more objects");
    if(more == "true") {
        page.next = root.value("NextContinuationToken");
        if(page.next.empty())
            throw Error("there are more objects, but the server doesn't say how to get them");
    }
    return page;
}

void listObjects(S3Conn& c, const std::string& bucket, const std::string& prefix,
    const std::function<void(const ListedObject&)>& visit)
{
    const std::string failure = "cannot list " + where(bucket, prefix) + ": ";
    std::set<std::string> tokens; // of all pages, so that a list that never ends is noticed
    ListingPage page;
    do {
        S3Request req = makeRequest("GET", bucket, "");
        req.maxBody = 64 * 1024 * 1024;
        req.query = {{"list-type", "2"}, {"prefix", prefix}, {"encoding-type", "url"}};
        if(!page.next.empty())
            req.query.push_back({"continuation-token", page.next});
        const Operation op = perform(c, req, "ListBucketResult");
        throwIfCancelled(c, op);
        if(op.answer != Answer::kSuccess)
            throw Error(failure + op.error);
        try {
            page = parseListingPage(op.document);
        }
        catch(const Error& e) {
            throw Error(failure + e.what());
        }
        if(!page.next.empty() && !tokens.insert(page.next).second)
            throw Error(failure + "the server wants to send the same page again");
        for(const ListedObject& object : page.objects)
            visit(object);
    } while(!page.next.empty());
}

VersioningStatus getVersioningStatus(S3Conn& c, const std::string& bucket)
{
    S3Request req = makeRequest("GET", bucket, "");
    req.query = {{"versioning", ""}};
    const Operation op = perform(c, req, "VersioningConfiguration");
    throwIfCancelled(c, op);
    if(op.answer != Answer::kSuccess)
        return {false, op.error};
    const std::string status = op.document.value("Status"); // there is none if it was never enabled
    const bool known = status.empty() || status == "Enabled" || status == "Suspended";
    return {known, known ? status : "the server says '" + status + "'"};
}

std::string deleteObject(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& version)
{
    S3Request req = makeRequest("DELETE", bucket, key);
    if(!version.empty())
        req.query = {{"versionId", version}};
    const Operation op = perform(c, req);
    return op.answer == Answer::kSuccess || op.response.status == 404 ? "" : op.error;
}

std::string createUpload(S3Conn& c, const std::string& bucket, const std::string& key)
{
    S3Request req = makeRequest("POST", bucket, key);
    req.query = {{"uploads", ""}};
    const Operation op = perform(c, req, "InitiateMultipartUploadResult");
    if(op.unclear) // we never learned its ID, so we can't abort it
        fprintf(stderr, "verbs3: a request to start a multipart upload of %s got no answer. An empty unfinished "
            "upload may be left in the bucket.\n", where(bucket, key).c_str());
    const std::string id = op.document.value("UploadId");
    if(op.answer != Answer::kSuccess || id.empty())
        throw Error("cannot start a multipart upload of " + where(bucket, key) + ": " +
            (op.error.empty() ? "the server's answer has no upload ID" : op.error));
    return id;
}

// Errors that rule out that an earlier attempt completed the upload: it still exists, with parts that don't fit.
static bool provesIncomplete(const Operation& op)
{
    const auto stated = parseServerError(op.response.body);
    return stated && (stated->code == "InvalidPart" || stated->code == "InvalidPartOrder" ||
        stated->code == "EntityTooSmall");
}

void completeUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id,
    const std::vector<std::string>& etags)
{
    std::string xml = "<CompleteMultipartUpload xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
    for(size_t i = 0; i < etags.size(); i++)
        xml += "<Part><PartNumber>" + std::to_string(i + 1) + "</PartNumber><ETag>" + xmlEscape(etags[i]) +
            "</ETag></Part>";
    xml += "</CompleteMultipartUpload>";
    S3Request req = makeRequest("POST", bucket, key);
    req.query = {{"uploadId", id}};
    req.payload = HttpUpload{xml.data(), xml.size()};
    const Operation op = perform(c, req, "CompleteMultipartUploadResult");
    if(op.answer == Answer::kSuccess)
        return;
    // The upload is gone, and that can be the work of an earlier attempt. An object with this name proves nothing:
    // it can be older, even if it has the same size.
    const bool goneAfterRetry = op.response.status == 404 && op.attempts > 1;
    if(goneAfterRetry || (op.unclear && !provesIncomplete(op)))
        throw OutcomeUnknown("it is unknown whether the multipart upload of " + where(bucket, key) +
            " was completed: " + op.error + ". Check the object before you use it or upload it again. The upload ID is " +
            id);
    throw Error("cannot complete the multipart upload of " + where(bucket, key) + ": " + op.error);
}

bool abortUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id)
{
    // A part that was in flight can still land after the abort, so check and abort again if needed.
    for(int i = 0; i < 10 && !c.cancelled(); i++) {
        S3Request req = makeRequest("DELETE", bucket, key);
        req.query = {{"uploadId", id}};
        perform(c, req);
        req.method = "GET"; // ListParts
        if(perform(c, req).response.status == 404)
            return true;
        c.pause(0.2);
    }
    return false;
}
