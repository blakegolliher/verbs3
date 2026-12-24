// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3.h"

#include "protocol.h"
#include "xml.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <netdb.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <regex>
#include <set>
#include <sstream>
#include <unistd.h>

static std::string env(const char* name)
{
    const char* value = getenv(name);
    return value ? trim(value) : "";
}

static std::string firstSet(std::initializer_list<std::string> choices)
{
    for(const std::string& s : choices)
        if(!s.empty())
            return s;
    return "";
}

// Empty if there is no such file or section
static StringMap readSection(const std::string& file, const std::string& wanted)
{
    std::ifstream in(file);
    StringMap section;
    bool inside = false, group = false;
    for(std::string raw; std::getline(in, raw);) {
        const std::string line = trim(raw);
        if(line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        if(line[0] == '[')
            inside = trim(line.substr(1, line.find(']') - 1)) == wanted, group = false;
        else if(!group || !isspace((unsigned char)raw[0])) {
            // A name without a value, like "s3 =", starts a group of indented settings. Those aren't the profile's own.
            const size_t eq = line.find('=');
            const std::string value = eq == line.npos ? "" : trim(line.substr(eq + 1));
            group = value.empty();
            if(inside && !group)
                section[trim(line.substr(0, eq))] = value;
        }
    }
    return section;
}

static Endpoint findEndpoint(const std::string& url)
{
    static const std::regex format("(https?)://([A-Za-z0-9._-]+)(:([0-9]{1,5}))?/*");
    std::smatch m;
    Endpoint e;
    if(std::regex_match(url, m, format)) {
        e.tls = m[1] == "https";
        e.host = m[2];
        e.port = m[4].matched ? std::stoi(m[4]) : e.tls ? 443 : 80;
    }
    if(e.port < 1 || e.port > 65535)
        throw Error("bad endpoint '" + url + "', it must look like http://host:port or https://host:port");

    addrinfo hints{}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if(const int err = getaddrinfo(e.host.c_str(), nullptr, &hints, &found))
        throw Error("can't find an IPv4 address of " + e.host + ": " + gai_strerror(err));
    std::set<std::string> ips; // sorted, because DNS servers rotate their answers
    char text[INET_ADDRSTRLEN];
    for(const addrinfo* a = found; a; a = a->ai_next)
        ips.insert(inet_ntop(AF_INET, &((const sockaddr_in*)a->ai_addr)->sin_addr, text, sizeof text));
    freeaddrinfo(found);
    e.ips.assign(ips.begin(), ips.end());
    return e;
}

S3Config loadS3Config(const std::string& endpoint, const std::string& profileFlag, const std::string& region)
{
    const std::string profile = firstSet({profileFlag, env("AWS_PROFILE"), "default"}), home = env("HOME") + "/.aws/";
    const std::string credentialsFile = firstSet({env("AWS_SHARED_CREDENTIALS_FILE"), home + "credentials"});
    const std::string configFile = firstSet({env("AWS_CONFIG_FILE"), home + "config"});
    StringMap config = readSection(configFile, profile == "default" ? profile : "profile " + profile);

    S3Config cfg;
    cfg.region = firstSet({region, env("AWS_REGION"), env("AWS_DEFAULT_REGION"), config["region"], "us-east-1"});
    cfg.caFile = firstSet({env("AWS_CA_BUNDLE"), env("SSL_CERT_FILE")});
    for(const char* file : {"/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu
                            "/etc/pki/tls/certs/ca-bundle.crt",                  // Red Hat family
                            "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // Fedora
                            "/etc/ssl/ca-bundle.pem"})                           // SUSE
        if(cfg.caFile.empty() && access(file, R_OK) == 0)
            cfg.caFile = file;

    const std::string urls =
        firstSet({endpoint, env("AWS_ENDPOINT_URL_S3"), env("AWS_ENDPOINT_URL"), config["endpoint_url"]});
    if(urls.empty())
        throw Error("no S3 endpoint. Give one on the command line, in AWS_ENDPOINT_URL or as endpoint_url of profile " +
                    profile + " in " + configFile);
    std::istringstream list(urls + ","); // the comma makes getline() see an empty last item too
    size_t most = 0;
    for(std::string url; std::getline(list, url, ','); most = std::max(most, cfg.endpoints.back().ips.size()))
        cfg.endpoints.push_back(findEndpoint(trim(url)));
    for(size_t i = 0; i < most; i++)
        for(size_t e = 0; e < cfg.endpoints.size(); e++)
            if(i < cfg.endpoints[e].ips.size())
                cfg.paths.push_back({e, cfg.endpoints[e].ips[i]});

    StringMap keys = readSection(credentialsFile, profile);
    if(profileFlag.empty() && !env("AWS_ACCESS_KEY_ID").empty() && !env("AWS_SECRET_ACCESS_KEY").empty())
        keys = {{"aws_access_key_id", env("AWS_ACCESS_KEY_ID")},
                {"aws_secret_access_key", env("AWS_SECRET_ACCESS_KEY")},
                {"aws_session_token", env("AWS_SESSION_TOKEN")}};
    cfg.accessKey = keys["aws_access_key_id"];
    cfg.secretKey = keys["aws_secret_access_key"];
    cfg.sessionToken = keys["aws_session_token"];
    if(cfg.accessKey.empty() || cfg.secretKey.empty())
        throw Error("no credentials for profile " + profile + " in " + credentialsFile +
                    ". To set them: aws configure --profile " + profile);
    return cfg;
}

// Signature Version 4: https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html
static std::string hex(const std::string& bytes)
{
    std::string out;
    for(const unsigned char c : bytes)
        out += {"0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15]};
    return out;
}

static std::string sha256(const void* data, size_t len)
{
    unsigned char hash[32];
    if(EVP_Digest(data, len, hash, nullptr, EVP_sha256(), nullptr) != 1)
        throw Error("OpenSSL can't calculate SHA-256");
    return {hash, hash + 32};
}

static std::string hmacSha256(const std::string& key, const std::string& text)
{
    unsigned char mac[32];
    if(!HMAC(EVP_sha256(), key.data(), int(key.size()), (const unsigned char*)text.data(), text.size(), mac, nullptr))
        throw Error("OpenSSL can't calculate HMAC-SHA-256");
    return {mac, mac + 32};
}

std::string uriEncode(const std::string& s, bool keepSlash)
{
    static const std::string plain = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    std::string out;
    for(const unsigned char c : s)
        if(plain.find(char(c)) != plain.npos || (keepSlash && c == '/'))
            out += char(c);
        else
            out += {'%', "0123456789ABCDEF"[c >> 4], "0123456789ABCDEF"[c & 15]};
    return out;
}

// Sorted by name. That isn't the order of "name=value": the name "a" comes before "a-b", but "a=" after "a-b=".
static std::string canonicalQuery(const StringPairs& query)
{
    std::multiset<std::pair<std::string, std::string>> sorted;
    for(const auto& [name, value] : query)
        sorted.emplace(uriEncode(name, false), uriEncode(value, false));
    std::string out;
    for(const auto& [name, value] : sorted)
        out += (out.empty() ? "" : "&") + name + "=" + value;
    return out;
}

std::string authorization(const S3Config& cfg, SigningKey& cache, const std::string& method, const std::string& path,
                          const std::string& query, const StringMap& headers)
{
    const std::string time = headers.at("x-amz-date"), date = time.substr(0, 8);
    if(date != cache.date) {
        cache.key = "AWS4" + cfg.secretKey;
        for(const std::string& part : {date, cfg.region, std::string("s3"), std::string("aws4_request")})
            cache.key = hmacSha256(cache.key, part);
        cache.date = date;
    }

    std::string canonical = method + "\n" + path + "\n" + query + "\n", names;
    for(const auto& [name, value] : headers) {
        canonical += name + ":" + value + "\n";
        names += (names.empty() ? "" : ";") + name;
    }
    canonical += "\n" + names + "\n" + headers.at("x-amz-content-sha256");
    // Spaces in a row count as one. Only the values of headers have any.
    const auto bothSpaces = [](char a, char b) { return a == ' ' && b == ' '; };
    canonical.erase(std::unique(canonical.begin(), canonical.end(), bothSpaces), canonical.end());

    const std::string scope = date + "/" + cfg.region + "/s3/aws4_request";
    const std::string signature = hmacSha256(cache.key, "AWS4-HMAC-SHA256\n" + time + "\n" + scope + "\n" +
                                                            hex(sha256(canonical.data(), canonical.size())));
    return "AWS4-HMAC-SHA256 Credential=" + cfg.accessKey + "/" + scope + ", SignedHeaders=" + names +
           ", Signature=" + hex(signature);
}

std::optional<ServerError> parseServerError(const std::string& body)
{
    const auto root = parseXml(body);
    if(!root || root->name != "Error")
        return {};
    return ServerError{root->value("Code"), root->value("Message")};
}

std::string S3Response::header(const std::string& name) const
{
    const auto found = headers.find(toLower(name));
    return found == headers.end() ? "" : found->second;
}

std::string S3Response::errorText() const
{
    if(httpSucceeded())
        return "";
    std::string text = strFormat("HTTP %ld", status);
    if(status == 0 || status / 100 == 2) {
        text = "server " + serverIp + ": " + firstSet({curlError, curl ? curl_easy_strerror(curl) : "no response"});
    } else {
        if(const auto stated = parseServerError(body))
            text += ", " + stated->text();
        else if(status == 403) // the response to a HEAD has no body that explains it
            text += ": wrong credentials or no permission";
        else if(status == 404)
            text += ": not found";
        if(status == 412) // we ask for a certain version only when we download it in parts
            text += " (the object changed while it was being downloaded)";
    }
    std::replace_if(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; }, ' ');
    return text;
}

std::string rdmaProblem(const S3Response& r, bool put, uint64_t size)
{
    const std::string reply = r.header("x-amz-rdma-reply");
    const RdmaReply meaning = classifyReply(reply);
    if(meaning == RdmaReply::Declined)
        return "the server declined RDMA" + (r.status / 100 == 2 ? "" : " (" + r.errorText() + ")");
    // onBody() ends the transfer if the object comes over HTTP. The cause is the ignored token then, not the transport.
    const bool objectInBody = r.status / 100 == 2 && r.curl == CURLE_WRITE_ERROR;
    if(!r.httpSucceeded() && !(objectInBody && meaning == RdmaReply::Absent))
        return r.errorText();
    if(meaning == RdmaReply::Absent)
        return std::string("the server doesn't support RDMA, it ignored the RDMA token") +
               (put ? ". It probably stored an empty object" : "");
    if(meaning == RdmaReply::Failed)
        return "the RDMA transfer failed, the server's reply is '" + reply + "'";

    const auto moved = r.headers.find("x-amz-rdma-bytes-transferred");
    if(moved == r.headers.end())
        return put ? "" : "the server didn't say how many bytes it moved by RDMA";
    if(moved->second != std::to_string(size))
        return "the server moved '" + moved->second + "' bytes by RDMA instead of " + std::to_string(size);
    return "";
}

std::string payloadProblem(const S3Request& q, const S3Response& r)
{
    if(const auto* rdma = std::get_if<RdmaTransfer>(&q.payload))
        return rdmaProblem(r, q.method == "PUT", rdma->size);
    if(!r.httpSucceeded())
        return r.errorText();
    if(const auto* http = std::get_if<HttpDownload>(&q.payload); http && r.downloaded != http->size)
        return strFormat("got %zu bytes instead of %zu", r.downloaded, http->size);
    return "";
}

// Nobody may be able to replay or forge a request from a log
static std::string withoutSecrets(const std::string& head)
{
    std::istringstream in(head);
    std::string out;
    for(std::string line; std::getline(in, line); out += line + "\n")
        for(const char* secret : {"authorization:", "x-amz-security-token:"})
            if(toLower(line).starts_with(secret))
                line = std::string(secret) + " [removed]\r";
    return out;
}

void S3Conn::append(HeaderList& list, const std::string& line)
{
    curl_slist* const longer = curl_slist_append(list.get(), line.c_str());
    if(!longer) // the list is as it was
        throw Error("libcurl can't store a header: not enough memory");
    (void)list.release(); // it is a part of the longer one
    list.reset(longer);
}

template<typename T> void S3Conn::set(CURLoption option, T value)
{
    if(const CURLcode error = curl_easy_setopt(curl.get(), option, value); error != CURLE_OK)
        throw Error(strFormat("libcurl doesn't accept option %d: %s", int(option), curl_easy_strerror(error)));
}

S3Conn::S3Conn(const S3Config& cfg, size_t index)
    : cfg(cfg), route(cfg.paths.at(index % std::max<size_t>(1, cfg.paths.size()))),
      connectTo(nullptr, curl_slist_free_all), headerList(nullptr, curl_slist_free_all)
{
    static const CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT); // once, and thread-safe
    curl.reset(initialized == CURLE_OK ? curl_easy_init() : nullptr);
    if(!curl)
        throw Error("can't initialize libcurl");
    const std::pair<CURLoption, long> settings[] = {
        {CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1}, {CURLOPT_PATH_AS_IS, 1}, // "/../" is a part of the key
        {CURLOPT_NOSIGNAL, 1}, {CURLOPT_TCP_NODELAY, 1}, {CURLOPT_TCP_KEEPALIVE, 1}, {CURLOPT_CONNECTTIMEOUT, 5},
        {CURLOPT_SSL_VERIFYPEER, cfg.insecure ? 0 : 1}, {CURLOPT_SSL_VERIFYHOST, cfg.insecure ? 0 : 2},
        {CURLOPT_NOPROGRESS, 0}, {CURLOPT_VERBOSE, cfg.verbose ? 1 : 0}}; // both for the sake of the callbacks
    for(const auto& [option, value] : settings)
        set(option, value);
    for(const CURLoption option : {CURLOPT_HEADERDATA, CURLOPT_WRITEDATA, CURLOPT_XFERINFODATA, CURLOPT_DEBUGDATA})
        set(option, this);
    set(CURLOPT_HEADERFUNCTION, onHeader);
    set(CURLOPT_WRITEFUNCTION, onBody);
    set(CURLOPT_XFERINFOFUNCTION, onProgress);
    set(CURLOPT_DEBUGFUNCTION, onDebug);
    set(CURLOPT_ERRORBUFFER, errorBuffer);
    set(CURLOPT_PROXY, ""); // overrides the environment
    // Connects to our address whatever the host is, and to the same port. URL, Host and TLS keep the host name.
    append(connectTo, "::" + route.ip + ":");
    set(CURLOPT_CONNECT_TO, connectTo.get());
    if(!route.source.empty())
        set(CURLOPT_INTERFACE, ("host!" + route.source).c_str());
    if(!cfg.caFile.empty()) {
        set(CURLOPT_CAINFO, cfg.caFile.c_str());
        set(CURLOPT_CAPATH, static_cast<const char*>(nullptr)); // trust only this file
    }
}

static bool hasBody(const S3Request& req) // it may be empty
{
    return req.method == "PUT" || req.method == "POST";
}

// libcurl would leave such a payload out, or put it where nobody looks for it
static void checkPayload(const S3Request& req)
{
    bool possible = true;
    if(const auto* p = std::get_if<HttpUpload>(&req.payload))
        possible = hasBody(req) && (p->data || p->size == 0);
    if(const auto* p = std::get_if<HttpDownload>(&req.payload))
        possible = req.method == "GET" && (p->data || p->size == 0);
    if(const auto* p = std::get_if<RdmaTransfer>(&req.payload))
        possible = (req.method == "GET" || req.method == "PUT") && p->size > 0 && !p->token.empty();
    if(!possible)
        throw Error("a " + req.method + " request can't carry this payload");
}

static size_t payloadSize(const Payload& payload)
{
    if(const auto* p = std::get_if<HttpUpload>(&payload))
        return p->size;
    if(const auto* p = std::get_if<HttpDownload>(&payload))
        return p->size;
    if(const auto* p = std::get_if<RdmaTransfer>(&payload))
        return p->size;
    return 0;
}

void S3Conn::setHeaders(const StringMap& headers)
{
    HeaderList list(nullptr, curl_slist_free_all);
    append(list, "Expect:"); // this form removes libcurl's own header
    for(const auto& [name, value] : headers)
        append(list, value.empty() ? name + ";" : name + ": " + value);
    set(CURLOPT_HTTPHEADER, list.get());
    headerList = std::move(list); // frees the list of the request before, which libcurl could still access until now
}

// The request line in the form that is signed, which must be the form that is sent
struct S3Conn::Target {
    std::string path, query; // encoded, the query without a '?'
};

static std::string currentTime() // as x-amz-date needs it
{
    char text[32];
    const time_t seconds = time(nullptr);
    tm utc{};
    strftime(text, sizeof text, "%Y%m%dT%H%M%SZ", gmtime_r(&seconds, &utc));
    return text;
}

// The hash of the body, or that there is none. Hashing a large body would make TCP look slower than it is, and RDMA
// moves data that isn't in the body.
static std::string contentHash(const Payload& payload)
{
    constexpr size_t MAX_HASHED = 1 << 20;
    const auto* const upload = std::get_if<HttpUpload>(&payload);
    const size_t size = upload ? upload->size : 0;
    if(std::holds_alternative<RdmaTransfer>(payload) || size > MAX_HASHED)
        return "UNSIGNED-PAYLOAD";
    return hex(sha256(size ? upload->data : "", size));
}

StringMap S3Conn::signedHeaders(const S3Request& req, const Target& target)
{
    StringMap headers;
    for(const auto& [name, value] : req.headers)
        if(const auto [it, added] = headers.emplace(toLower(name), trim(value)); !added)
            it->second += "," + trim(value);
    if(hasBody(req))
        headers.emplace("content-type", "application/octet-stream");
    headers["x-amz-content-sha256"] = contentHash(req.payload);
    headers["x-amz-date"] = currentTime();
    headers["host"] = endpoint().authority(); // not left to libcurl, because what is signed must be what is sent
    if(!cfg.sessionToken.empty())
        headers["x-amz-security-token"] = cfg.sessionToken;
    if(const auto* rdma = std::get_if<RdmaTransfer>(&req.payload))
        headers["x-amz-rdma-token"] = rdma->token;
    headers["authorization"] = authorization(cfg, signingKey, req.method, target.path, target.query, headers);
    return headers;
}

// Tells libcurl everything that differs between requests. All of it is set every time, so nothing is left of the
// request before.
void S3Conn::configure(const S3Request& req, const Target& target)
{
    const std::string url = (endpoint().tls ? "https://" : "http://") + endpoint().authority() + target.path;
    set(CURLOPT_URL, (target.query.empty() ? url : url + "?" + target.query).c_str());

    const auto* const upload = std::get_if<HttpUpload>(&req.payload);
    const size_t bodySize = upload ? upload->size : 0;
    set(CURLOPT_HTTPGET, 1L); // also undoes the settings for a body or HEAD
    if(hasBody(req)) {
        set(CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(bodySize));
        // libcurl doesn't copy it. Null would make it ask a callback for the data.
        set(CURLOPT_POSTFIELDS, bodySize ? upload->data : "");
    } else if(req.method == "HEAD") {
        set(CURLOPT_NOBODY, 1L);
    }
    set(CURLOPT_CUSTOMREQUEST, req.method.c_str());

    // Large buffers make TCP fast, but they are a waste for the many requests that have no body
    const auto* const download = std::get_if<HttpDownload>(&req.payload);
    const long receiveSize = download ? long(download->size) : 0;
    set(CURLOPT_UPLOAD_BUFFERSIZE, std::clamp(long(bodySize), 64L << 10, 2L << 20));
    set(CURLOPT_BUFFERSIZE, std::clamp(receiveSize, 16L << 10, long(CURL_MAX_READ_SIZE)));
    set(CURLOPT_TIMEOUT_MS, long(60000 + payloadSize(req.payload) / 10000)); // 10 MB/s
}

CURL* S3Conn::start(const S3Request& req)
{
    checkPayload(req);
    request = &req;
    response = {};
    response.serverIp = route.ip;
    cancelSeen = errorBuffer[0] = 0;
    callbackFailed = false;

    const std::string key = req.key.empty() ? "" : "/" + uriEncode(req.key, true);
    const Target target{"/" + uriEncode(req.bucket, false) + key, canonicalQuery(req.query)};
    setHeaders(signedHeaders(req, target));
    configure(req, target);
    started = now();
    return curl.get();
}

S3Response S3Conn::finish(CURLcode result)
{
    response.curl = callbackFailed ? CURLE_OUT_OF_MEMORY : result;
    if(response.curl != result)
        response.curlError = "there was not enough memory for the server's answer";
    if(result != CURLE_OK)
        response.curlError = firstSet({response.curlError, errorBuffer, curl_easy_strerror(result)});
    if(response.status < 200) // the connection broke after a 100 Continue
        response.status = 0, response.headers.clear();
    if(result == CURLE_INTERFACE_FAILED)
        response.curlError = "can't connect from the local address " + route.source + ": " + response.curlError;
    checkLocalAddress();
    response.seconds = now() - started;
    busy += response.seconds;
    response.requestHead = withoutSecrets(response.requestHead);
    response.responseHead = withoutSecrets(response.responseHead);
    return std::move(response);
}

// Another local address can mean another NIC. Then the reply says nothing about the RDMA data, see route.h.
void S3Conn::checkLocalAddress()
{
    const char* used = nullptr;
    if(curl_easy_getinfo(curl.get(), CURLINFO_LOCAL_IP, &used) != CURLE_OK || !used || !*used) // it never connected
        return;
    if(route.source.empty() || route.source == used)
        return;
    response.curl = CURLE_INTERFACE_FAILED;
    response.curlError = std::string("the connection uses the local address ") + used + " instead of " + route.source;
}

template<typename Function> size_t S3Conn::contain(Function function) noexcept
{
    try {
        return function();
    }
    catch(...) {
        callbackFailed = true;
        return 0; // ends the transfer
    }
}

size_t S3Conn::onHeader(char* data, size_t size, size_t count, void* self)
{
    S3Conn& c = *static_cast<S3Conn*>(self);
    return c.contain([&] {
        c.addHeader(std::string(data, size * count));
        return size * count;
    });
}

void S3Conn::addHeader(const std::string& line)
{
    if(line.starts_with("HTTP/")) { // a new response, the one before was a 100 Continue
        sscanf(line.c_str(), "HTTP/%*s %ld", &response.status);
        response.headers.clear();
        response.responseHead.clear();
    } else if(const size_t colon = line.find(':'); colon != line.npos)
        response.headers[toLower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    if(cfg.verbose)
        response.responseHead += line;
}

size_t S3Conn::onBody(char* data, size_t size, size_t count, void* self)
{
    S3Conn& c = *static_cast<S3Conn*>(self);
    return c.contain([&] { return c.addBody(data, size * count) ? size * count : 0; });
}

bool S3Conn::addBody(const char* data, size_t size)
{
    S3Response& r = response;
    const bool success = r.status / 100 == 2; // the body of an error is a message
    if(success && std::holds_alternative<RdmaTransfer>(request->payload) && size + r.body.size() > request->maxBody) {
        r.curlError = "the server sent the object over HTTP instead of RDMA";
        return false;
    }
    const auto* download = success ? std::get_if<HttpDownload>(&request->payload) : nullptr;
    if(!download) {
        r.body.append(data, std::min(size, request->maxBody - r.body.size()));
        return true;
    }
    if(size > download->size - r.downloaded) {
        r.curlError = strFormat("the server sent more than the expected %zu bytes", download->size);
        return false;
    }
    memcpy(static_cast<char*>(download->data) + r.downloaded, data, size);
    r.downloaded += size;
    return true;
}

int S3Conn::onProgress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    S3Conn& c = *static_cast<S3Conn*>(self);
    if(!c.cancelled())
        return 0;
    if(c.cancelSeen == 0)
        c.cancelSeen = now();
    const bool onlyReads = c.request->method == "GET" || c.request->method == "HEAD";
    if(!onlyReads && now() - c.cancelSeen < 3)
        return 0;
    c.response.curlError = "cancelled"; // short enough to need no memory
    return 1;
}

void S3Conn::pause(double seconds)
{
    const double start = now(), end = start + seconds;
    for(double left = seconds; left > 0 && !cancelled(); left = end - now())
        usleep(useconds_t(std::min(left, 0.02) * 1e6) + 1);
    busy += now() - start;
}

int S3Conn::onDebug(CURL*, curl_infotype type, char* data, size_t size, void* self)
{
    S3Conn& c = *static_cast<S3Conn*>(self);
    if(type == CURLINFO_HEADER_OUT)
        c.contain([&] {
            c.response.requestHead.append(data, size);
            return size;
        });
    return 0;
}
