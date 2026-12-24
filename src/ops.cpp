// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "ops.h"

#include <cstring>
#include <unistd.h>

#include "rdma.h"
#include "util.h"

static constexpr int ATTEMPTS = 4;

bool retryable(const S3Response& r, bool rdma)
{
    const RdmaReply reply = classifyReply(r.header("x-amz-rdma-reply"));
    if(r.curl == CURLE_ABORTED_BY_CALLBACK || r.curl == CURLE_WRITE_ERROR) // cancelled, or a body we didn't ask for
        return false;
    if(rdma && (reply == RdmaReply::Declined || (reply == RdmaReply::Absent && r.status / 100 == 2)))
        return false;
    if(r.status == 0 || r.curl != CURLE_OK || r.ok()) // ok: RDMA failed behind a good status
        return true;
    return r.status == 408 || r.status == 429 || r.status == 500 || r.status == 502 || r.status == 503 ||
        r.status == 504 || xmlValue(r.body, "Code") == "RequestTimeout";
}

// `unanswered` counts the attempts that got no reply, so the server may or may not have acted on them.
static S3Response control(S3Conn& c, const S3Request& req, int* unanswered = nullptr)
{
    for(int i = 1;; i++) {
        S3Response r;
        r.curl = CURLE_ABORTED_BY_CALLBACK;
        if(c.cancelled())
            return r;
        r = c.run(req);
        if(unanswered && r.curl != CURLE_OK)
            ++*unanswered;
        if((r.ok() && !r.body.starts_with("<Error")) || i == ATTEMPTS || !retryable(r, false))
            return r;
        usleep(100000 << (2 * (i - 1)));
    }
}

static S3Request request(const char* method, const std::string& bucket, const std::string& key)
{
    S3Request r;
    r.method = method;
    r.bucket = bucket;
    r.key = key;
    return r;
}

static std::string where(const std::string& bucket, const std::string& key)
{
    return "s3://" + bucket + "/" + key;
}

std::optional<ObjectInfo> headObject(S3Conn& c, const std::string& bucket, const std::string& key)
{
    const S3Response r = control(c, request("HEAD", bucket, key));
    if(r.status == 404)
        return {};
    if(!r.ok())
        throw Error(where(bucket, key) + ": " + r.error());
    const std::string length = r.header("content-length");
    const auto size = parseByteCount(length);
    if(!size)
        throw Error(where(bucket, key) + ": the server didn't say how long the object is, its Content-Length is " +
            (length.empty() ? "missing" : "'" + length + "'"));
    ObjectInfo o;
    o.size = *size;
    o.etag = r.header("etag");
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

static std::string xmlUnescape(std::string s)
{
    static const std::pair<const char*, const char*> table[] = {
        {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&#39;", "'"}, {"&#34;", "\""}, {"&amp;", "&"}};
    for(const auto& [from, to] : table)
        for(size_t p = 0; (p = s.find(from, p)) != s.npos; p++)
            s.replace(p, strlen(from), to);
    return s;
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
        const S3Response r = control(c, req);
        if(!r.ok())
            throw Error("cannot list " + where(bucket, prefix) + ": " + r.error());
        const bool encoded = xmlValue(r.body, "EncodingType") == "url";
        for(size_t p = 0; (p = r.body.find("<Contents>", p)) != r.body.npos;) {
            const size_t end = r.body.find("</Contents>", p);
            const std::string item = r.body.substr(p, end - p);
            p = end;
            std::string key = xmlUnescape(xmlValue(item, "Key"));
            const auto size = parseByteCount(xmlValue(item, "Size"));
            if(!size)
                throw Error("cannot list " + where(bucket, prefix) + ": the size of " + key + " is '" +
                    xmlValue(item, "Size") + "'");
            ObjectInfo o;
            o.size = *size;
            o.etag = xmlUnescape(xmlValue(item, "ETag"));
            tm t{};
            if(strptime(xmlValue(item, "LastModified").c_str(), "%Y-%m-%dT%H:%M:%S", &t))
                o.modified = timegm(&t);
            out[encoded ? urlDecode(key) : key] = o;
        }
        next = xmlValue(r.body, "IsTruncated") == "true" ?
            xmlUnescape(xmlValue(r.body, "NextContinuationToken")) : "";
    } while(!next.empty());
    return out;
}

std::string createUpload(S3Conn& c, const std::string& bucket, const std::string& key)
{
    S3Request req = request("POST", bucket, key);
    req.query = {{"uploads", ""}};
    int unanswered = 0;
    const S3Response r = control(c, req, &unanswered);
    if(unanswered) // we never learned its ID, so we can't abort it
        fprintf(stderr, "verbs3: a request to start a multipart upload of %s got no answer. An empty unfinished "
            "upload may be left in the bucket.\n", where(bucket, key).c_str());
    const std::string id = xmlUnescape(xmlValue(r.body, "UploadId"));
    if(!r.ok() || id.empty())
        throw Error("cannot start a multipart upload for " + where(bucket, key) + ": " + r.error());
    return id;
}

void completeUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id,
    const std::vector<std::string>& etags, uint64_t size)
{
    std::string xml = "<CompleteMultipartUpload xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\">";
    for(size_t i = 0; i < etags.size(); i++)
        xml += "<Part><PartNumber>" + std::to_string(i + 1) + "</PartNumber><ETag>" + etags[i] + "</ETag></Part>";
    xml += "</CompleteMultipartUpload>";
    S3Request req = request("POST", bucket, key);
    req.query = {{"uploadId", id}};
    req.payload = HttpUpload{xml.data(), xml.size()};
    int unanswered = 0;
    const S3Response r = control(c, req, &unanswered);
    // S3 may answer 200 and put the error in the body.
    if(r.ok() && r.body.find("<Error>") == r.body.npos)
        return;
    // A retry finds no upload if the first attempt worked but its answer got lost.
    if(unanswered && r.status == 404)
        if(const auto o = headObject(c, bucket, key); o && o->size == size)
            return;
    throw Error("cannot complete the multipart upload of " + where(bucket, key) + ": " + r.error());
}

bool abortUpload(S3Conn& c, const std::string& bucket, const std::string& key, const std::string& id)
{
    // A part that was in flight can still land after the abort, so check and abort again if needed.
    for(int i = 0; i < 10; i++) {
        S3Request req = request("DELETE", bucket, key);
        req.query = {{"uploadId", id}};
        control(c, req);
        req.method = "GET"; // ListParts
        const S3Response r = control(c, req);
        if(r.status == 404)
            return true;
        usleep(200000);
    }
    return false;
}
