// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "ops.h"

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
    // 502 and 504 come from a gateway that got no answer from the server behind it
    if(r.curl != CURLE_OK || r.status == 0 || r.status == 502 || r.status == 504)
        return Answer::kUnclear;
    if(r.status == 408 || r.status == 429 || r.status == 500 || r.status == 503)
        return Answer::kTransientError;
    const auto stated = serverError(r.body);
    return stated && isTransient(stated->code) ? Answer::kTransientError : Answer::kPermanentError;
}

bool retryable(const S3Response& r, bool rdma)
{
    const RdmaReply reply = classifyReply(r.header("x-amz-rdma-reply"));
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
    op.error = op.response.error();
    if(op.answer != Answer::kSuccess || expectedRoot.empty())
        return;
    if(auto root = parseXml(op.response.body); root && root->name == expectedRoot)
        op.document = std::move(*root);
    else if(const auto stated = serverError(op.response.body)) { // S3 may notice it only after sending the status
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

static S3Request request(const char* method, const std::string& bucket, const std::string& key)
{
    S3Request r;
    r.method = method;
    r.bucket = bucket;
    r.key = key;
    return r;
}

std::optional<ObjectInfo> headObject(S3Conn& c, const std::string& bucket, const std::string& key)
{
    const Operation op = perform(c, request("HEAD", bucket, key));
    if(op.response.status == 404)
        return {};
    throwIfCancelled(c, op);
    if(op.answer != Answer::kSuccess)
        throw Error(where(bucket, key) + ": " + op.error);
    const std::string length = op.response.header("content-length");
    const auto size = parseByteCount(length);
    if(!size)
        throw Error(where(bucket, key) + ": the server didn't say how long the object is, its Content-Length is " +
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
        if(s[i] == '%' && i + 2 < s.size()) {
            out += char(strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        }
        else
            out += s[i] == '+' ? ' ' : s[i];
    }
    return out;
}

std::map<std::string, ObjectInfo> listPrefix(S3Conn& c, const std::string& bucket, const std::string& prefix)
{
    std::map<std::string, ObjectInfo> out;
    std::string next;
    do {
        S3Request req = request("GET", bucket, "");
        req.maxBody = 64 * 1024 * 1024;
        req.query = {{"list-type", "2"}, {"prefix", prefix}, {"encoding-type", "url"}};
        if(!next.empty())
            req.query.push_back({"continuation-token", next});
        const Operation op = perform(c, req, "ListBucketResult");
        throwIfCancelled(c, op);
        if(op.answer != Answer::kSuccess)
            throw Error("cannot list " + where(bucket, prefix) + ": " + op.error);
        const XmlElement& page = op.document;
        const bool encoded = page.value("EncodingType") == "url";
        for(const XmlElement& item : page.children) {
            if(item.name != "Contents")
                continue;
            const XmlElement* name = item.child("Key");
            const std::string key = name ? name->text : ""; // not trimmed: a key may end with a space
            const auto size = parseByteCount(item.value("Size"));
            if(!size)
                throw Error("cannot list " + where(bucket, prefix) + ": the size of " + key + " is '" +
                    item.value("Size") + "'");
            ObjectInfo o;
            o.size = *size;
            o.etag = item.value("ETag");
            tm t{};
            if(strptime(item.value("LastModified").c_str(), "%Y-%m-%dT%H:%M:%S", &t))
                o.modified = timegm(&t);
            out[encoded ? urlDecode(key) : key] = o;
        }
        next = page.value("IsTruncated") == "true" ? page.value("NextContinuationToken") : "";
    } while(!next.empty());
    return out;
}

std::string createUpload(S3Conn& c, const std::string& bucket, const std::string& key)
{
    S3Request req = request("POST", bucket, key);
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
    const auto stated = serverError(op.response.body);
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
    S3Request req = request("POST", bucket, key);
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
        S3Request req = request("DELETE", bucket, key);
        req.query = {{"uploadId", id}};
        perform(c, req);
        req.method = "GET"; // ListParts
        if(perform(c, req).response.status == 404)
            return true;
        c.pause(0.2);
    }
    return false;
}
