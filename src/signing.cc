// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "signing.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <set>

#include "util.h"

namespace verbs3 {

static std::string Hex(const std::string& bytes) {
  std::string out;
  for (const char byte : bytes) {
    const unsigned value = static_cast<unsigned char>(byte);
    out += {"0123456789abcdef"[value >> 4], "0123456789abcdef"[value & 15]};
  }
  return out;
}

static std::string Sha256(const void* data, size_t len) {
  unsigned char hash[32];
  if (EVP_Digest(data, len, hash, nullptr, EVP_sha256(), nullptr) != 1) {
    throw Error("OpenSSL can't calculate SHA-256");
  }
  return {hash, hash + 32};
}

static std::string HmacSha256(const std::string& key, const std::string& text) {
  unsigned char mac[32];
  const auto* const data = reinterpret_cast<const unsigned char*>(text.data());
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data,
            text.size(), mac, nullptr)) {
    throw Error("OpenSSL can't calculate HMAC-SHA-256");
  }
  return {mac, mac + 32};
}

std::string Sha256Hex(const void* data, size_t size) {
  return Hex(Sha256(data, size));
}

std::string UriEncode(const std::string& s, bool keep_slash) {
  static const std::string kPlain =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  std::string out;
  for (const char c : s) {
    if (kPlain.find(c) != kPlain.npos || (keep_slash && c == '/')) {
      out += c;
    } else {
      const unsigned value = static_cast<unsigned char>(c);
      out +=
          {'%', "0123456789ABCDEF"[value >> 4], "0123456789ABCDEF"[value & 15]};
    }
  }
  return out;
}

// Sorted by name. That isn't the order of "name=value": the name "a" comes
// before "a-b", but "a=" after "a-b=".
std::string CanonicalQuery(const StringPairs& query) {
  std::multiset<std::pair<std::string, std::string>> sorted;
  for (const auto& [name, value] : query) {
    sorted.emplace(UriEncode(name, false), UriEncode(value, false));
  }
  std::string out;
  for (const auto& [name, value] : sorted) {
    out += (out.empty() ? "" : "&") + name + "=" + value;
  }
  return out;
}

std::string Authorization(const S3Config& cfg, SigningKey& cache,
                          const std::string& method, const std::string& path,
                          const std::string& query, const StringMap& headers) {
  const std::string time = headers.at("x-amz-date"), date = time.substr(0, 8);
  if (date != cache.date) {
    cache.key = "AWS4" + cfg.secret_key;
    for (const std::string& part :
         {date, cfg.region, std::string("s3"), std::string("aws4_request")}) {
      cache.key = HmacSha256(cache.key, part);
    }
    cache.date = date;
  }

  std::string canonical = method + "\n" + path + "\n" + query + "\n", names;
  for (const auto& [name, value] : headers) {
    canonical += name + ":" + value + "\n";
    names += (names.empty() ? "" : ";") + name;
  }
  canonical += "\n" + names + "\n" + headers.at("x-amz-content-sha256");
  // Spaces in a row count as one. Only the values of headers have any.
  const auto both_spaces = [](char a, char b) { return a == ' ' && b == ' '; };
  canonical.erase(std::unique(canonical.begin(), canonical.end(), both_spaces),
                  canonical.end());

  const std::string scope = date + "/" + cfg.region + "/s3/aws4_request";
  const std::string signature =
      HmacSha256(cache.key, "AWS4-HMAC-SHA256\n" + time + "\n" + scope + "\n" +
                                Sha256Hex(canonical.data(), canonical.size()));
  return "AWS4-HMAC-SHA256 Credential=" + cfg.access_key + "/" + scope +
         ", SignedHeaders=" + names + ", Signature=" + Hex(signature);
}

}  // namespace verbs3
