// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "signing.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include "util.h"

namespace verbs3 {
namespace {

constexpr size_t kHashSize = 32;

// Returns the hash as raw bytes. Throws Error.
std::string Sha256(const void* data, size_t size) {
  unsigned char hash[kHashSize];
  if (EVP_Digest(data, size, hash, nullptr, EVP_sha256(), nullptr) != 1) {
    throw Error("OpenSSL can't calculate SHA-256");
  }
  return {hash, hash + kHashSize};
}

// Returns the authentication code as raw bytes. Throws Error.
std::string HmacSha256(const std::string& key, const std::string& text) {
  unsigned char code[kHashSize];
  const auto* const data = reinterpret_cast<const unsigned char*>(text.data());
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data,
           text.size(), code, nullptr) == nullptr) {
    throw Error("OpenSSL can't calculate HMAC-SHA-256");
  }
  return {code, code + kHashSize};
}

// Returns the bytes in hexadecimal digits.
std::string Hex(std::string_view bytes) {
  constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  for (const char byte : bytes) {
    const auto value = static_cast<unsigned char>(byte);
    text += {kDigits[value / 16], kDigits[value % 16]};
  }
  return text;
}

// Returns true for what a URL may contain as it is, wherever it stands.
bool IsUnreserved(char character) {
  constexpr std::string_view kUnreserved =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  return kUnreserved.find(character) != std::string_view::npos;
}

// Appends the character in the form that it has in a URL.
void AppendEncoded(std::string& text, char character) {
  constexpr char kDigits[] = "0123456789ABCDEF";
  if (IsUnreserved(character)) {
    text += character;
    return;
  }
  const auto value = static_cast<unsigned char>(character);
  text += {'%', kDigits[value / 16], kDigits[value % 16]};
}

}  // namespace

std::string UriEncode(std::string_view text) {
  std::string encoded;
  for (const char character : text) {
    AppendEncoded(encoded, character);
  }
  return encoded;
}

std::string UriEncodePath(std::string_view path) {
  std::string encoded;
  for (const char character : path) {
    if (character == '/') {
      encoded += character;
    } else {
      AppendEncoded(encoded, character);
    }
  }
  return encoded;
}

std::string CanonicalQuery(const StringPairs& query) {
  StringPairs encoded;
  for (const auto& [name, value] : query) {
    encoded.emplace_back(UriEncode(name), UriEncode(value));
  }
  // By name. That isn't the order of "name=value": the name "a" comes before
  // "a-b", but "a=" after "a-b=".
  std::sort(encoded.begin(), encoded.end());
  std::string text;
  for (const auto& [name, value] : encoded) {
    text += (text.empty() ? "" : "&") + name + "=" + value;
  }
  return text;
}

std::string Sha256Hex(const void* data, size_t size) {
  return Hex(Sha256(data, size));
}

std::string Signer::Authorization(const std::string& method,
                                  const std::string& path,
                                  const std::string& query,
                                  const StringMap& headers) {
  const std::string& time = headers.at("x-amz-date");
  const std::string date = time.substr(0, 8);
  if (date != key_date_) {
    const std::string date_key = HmacSha256("AWS4" + config_->secret_key, date);
    const std::string region_key = HmacSha256(date_key, config_->region);
    const std::string service_key = HmacSha256(region_key, "s3");
    key_ = HmacSha256(service_key, "aws4_request");
    key_date_ = date;
  }

  std::string names;
  std::string canonical = method + "\n" + path + "\n" + query + "\n";
  for (const auto& [name, value] : headers) {
    canonical += name + ":" + value + "\n";
    names += (names.empty() ? "" : ";") + name;
  }
  canonical += "\n" + names + "\n" + headers.at("x-amz-content-sha256");
  // Spaces in a row count as one. Only the values of headers have any.
  const auto both_spaces = [](char left, char right) {
    return left == ' ' && right == ' ';
  };
  canonical.erase(std::unique(canonical.begin(), canonical.end(), both_spaces),
                  canonical.end());

  const std::string scope = date + "/" + config_->region + "/s3/aws4_request";
  const std::string signature =
      HmacSha256(key_, "AWS4-HMAC-SHA256\n" + time + "\n" + scope + "\n" +
                           Sha256Hex(canonical.data(), canonical.size()));
  return "AWS4-HMAC-SHA256 Credential=" + config_->access_key + "/" + scope +
         ", SignedHeaders=" + names + ", Signature=" + Hex(signature);
}

}  // namespace verbs3
