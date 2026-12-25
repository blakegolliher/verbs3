// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_config.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "util.h"

namespace verbs3 {
namespace {

constexpr int kHttpPort = 80;
constexpr int kHttpsPort = 443;
constexpr int kLastPort = 65535;

// Returns the port of a URL that names none.
int DefaultPort(bool tls) { return tls ? kHttpsPort : kHttpPort; }

// ---- Settings ---------------------------------------------------------------

// The settings of a profile, by name.
using Settings = std::map<std::string, std::string>;

// Returns the setting, or an empty string if there is none with this name.
std::string ValueOf(const Settings& settings, const std::string& name) {
  const auto found = settings.find(name);
  return found == settings.end() ? "" : found->second;
}

// Returns the environment variable, or an empty string if there is none.
std::string Environment(const char* name) {
  const char* const value = std::getenv(name);
  return value == nullptr ? "" : Trim(value);
}

// Reads one section of a file in the format of the AWS CLI. Returns an empty
// map if there is no such file or section.
Settings ReadSection(const std::string& path, const std::string& name) {
  std::ifstream file(path);
  Settings settings;
  bool is_in_section = false;
  // A name without a value, such as "s3 =", starts a group of indented
  // settings. Those aren't the profile's own.
  bool is_in_group = false;
  std::string raw_line;
  while (std::getline(file, raw_line)) {
    const std::string line = Trim(raw_line);
    if (line.empty() || line.front() == '#' || line.front() == ';') {
      continue;
    }
    if (line.front() == '[') {
      is_in_section = Trim(line.substr(1, line.find(']') - 1)) == name;
      is_in_group = false;
      continue;
    }
    const bool is_indented =
        std::isspace(static_cast<unsigned char>(raw_line.front())) != 0;
    if (is_in_group && is_indented) {
      continue;
    }
    const size_t equals = line.find('=');
    const std::string value =
        equals == std::string::npos ? "" : Trim(line.substr(equals + 1));
    is_in_group = value.empty();
    if (is_in_section && !is_in_group) {
      settings[Trim(line.substr(0, equals))] = value;
    }
  }
  return settings;
}

// Returns true if there is an access key and a secret key.
bool HaveBothKeys(const Settings& keys) {
  return !ValueOf(keys, "aws_access_key_id").empty() &&
         !ValueOf(keys, "aws_secret_access_key").empty();
}

// Returns the keys of the environment, if it may be used and has both, or else
// those of the profile. Throws Error if there are none.
Settings LoadKeys(bool may_use_environment, const std::string& profile,
                  const std::string& path) {
  if (may_use_environment) {
    const Settings keys = {
        {"aws_access_key_id", Environment("AWS_ACCESS_KEY_ID")},
        {"aws_secret_access_key", Environment("AWS_SECRET_ACCESS_KEY")},
        {"aws_session_token", Environment("AWS_SESSION_TOKEN")}};
    if (HaveBothKeys(keys)) {
      return keys;
    }
  }
  const Settings keys = ReadSection(path, profile);
  if (!HaveBothKeys(keys)) {
    throw Error("no credentials for profile " + profile + " in " + path +
                ". To set them: aws configure --profile " + profile);
  }
  return keys;
}

// Returns the file with the certificates that the system trusts, because a
// static libcurl doesn't know where that is. Returns an empty string if it is
// at none of the usual places.
std::string FindCaFile() {
  constexpr const char* kUsualPlaces[] = {
      // Debian, Ubuntu.
      "/etc/ssl/certs/ca-certificates.crt",
      // The Red Hat family.
      "/etc/pki/tls/certs/ca-bundle.crt",
      // Fedora.
      "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
      // SUSE.
      "/etc/ssl/ca-bundle.pem",
  };
  for (const char* const path : kUsualPlaces) {
    if (access(path, R_OK) == 0) {
      return path;
    }
  }
  return "";
}

// ---- Endpoints --------------------------------------------------------------

// Returns true for a name or an IPv4 address, as far as the characters tell.
bool IsHostName(std::string_view text) {
  const auto is_allowed = [](char character) {
    return std::isalnum(static_cast<unsigned char>(character)) != 0 ||
           character == '.' || character == '_' || character == '-';
  };
  return !text.empty() && std::all_of(text.begin(), text.end(), is_allowed);
}

// Takes a URL apart, without looking for the addresses of the host. Returns
// nothing if it isn't an endpoint.
std::optional<Endpoint> ParseEndpoint(std::string_view url) {
  constexpr std::string_view kHttp = "http://";
  constexpr std::string_view kHttps = "https://";
  Endpoint endpoint;
  endpoint.tls = url.starts_with(kHttps);
  if (!endpoint.tls && !url.starts_with(kHttp)) {
    return std::nullopt;
  }
  url.remove_prefix(endpoint.tls ? kHttps.size() : kHttp.size());
  while (url.ends_with('/')) {
    url.remove_suffix(1);
  }

  const size_t colon = url.find(':');
  endpoint.host = url.substr(0, colon);
  const std::optional<int> port =
      colon == std::string_view::npos
          ? DefaultPort(endpoint.tls)
          : ParseInt(url.substr(colon + 1), 1, kLastPort);
  if (!IsHostName(endpoint.host) || !port) {
    return std::nullopt;
  }
  endpoint.port = *port;
  return endpoint;
}

// Returns the IPv4 addresses of a host. They are sorted, because DNS servers
// rotate their answers. Throws Error if there are none.
std::vector<std::string> AddressesOf(const std::string& host) {
  struct FreeAddresses {
    void operator()(addrinfo* addresses) const { freeaddrinfo(addresses); }
  };
  addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* first = nullptr;
  const int error = getaddrinfo(host.c_str(), nullptr, &hints, &first);
  if (error != 0) {
    throw Error("can't find an IPv4 address of " + host + ": " +
                gai_strerror(error));
  }
  const std::unique_ptr<addrinfo, FreeAddresses> addresses(first);

  std::set<std::string> ips;
  for (const addrinfo* address = first; address != nullptr;
       address = address->ai_next) {
    const auto* const ipv4 =
        reinterpret_cast<const sockaddr_in*>(address->ai_addr);
    char text[INET_ADDRSTRLEN];
    ips.insert(inet_ntop(AF_INET, &ipv4->sin_addr, text, sizeof(text)));
  }
  return {ips.begin(), ips.end()};
}

// Returns the endpoints of a comma-separated list of URLs. Throws Error.
std::vector<Endpoint> FindEndpoints(const std::string& urls) {
  std::vector<Endpoint> endpoints;
  for (const std::string& url : Split(urls, ',')) {
    std::optional<Endpoint> endpoint = ParseEndpoint(url);
    if (!endpoint) {
      throw Error("bad endpoint '" + url +
                  "', it must look like http://host:port or https://host:port");
    }
    endpoint->ips = AddressesOf(endpoint->host);
    endpoints.push_back(*endpoint);
  }
  return endpoints;
}

// Returns the paths to all addresses: the first address of each endpoint, then
// the second of each, and so on.
std::vector<Path> PathsTo(const std::vector<Endpoint>& endpoints) {
  size_t most_addresses = 0;
  for (const Endpoint& endpoint : endpoints) {
    most_addresses = std::max(most_addresses, endpoint.ips.size());
  }
  std::vector<Path> paths;
  for (size_t address = 0; address < most_addresses; ++address) {
    for (size_t i = 0; i < endpoints.size(); ++i) {
      if (address < endpoints[i].ips.size()) {
        Path path;
        path.endpoint = i;
        path.ip = endpoints[i].ips[address];
        paths.push_back(path);
      }
    }
  }
  return paths;
}

}  // namespace

std::string Endpoint::Authority() const {
  return port == DefaultPort(tls) ? host : host + ":" + std::to_string(port);
}

S3Config LoadS3Config(const std::string& endpoints,
                      const std::string& profile_option,
                      const std::string& region) {
  const std::string profile =
      FirstNonEmpty({profile_option, Environment("AWS_PROFILE"), "default"});
  const std::string directory = Environment("HOME") + "/.aws/";
  const std::string key_file = FirstNonEmpty(
      {Environment("AWS_SHARED_CREDENTIALS_FILE"), directory + "credentials"});
  const std::string settings_file =
      FirstNonEmpty({Environment("AWS_CONFIG_FILE"), directory + "config"});
  const Settings settings = ReadSection(
      settings_file, profile == "default" ? profile : "profile " + profile);

  S3Config config;
  config.region = FirstNonEmpty({region, Environment("AWS_REGION"),
                                 Environment("AWS_DEFAULT_REGION"),
                                 ValueOf(settings, "region"), "us-east-1"});
  config.ca_file = FirstNonEmpty({Environment("AWS_CA_BUNDLE"),
                                  Environment("SSL_CERT_FILE"), FindCaFile()});
  const std::string urls = FirstNonEmpty(
      {endpoints, Environment("AWS_ENDPOINT_URL_S3"),
       Environment("AWS_ENDPOINT_URL"), ValueOf(settings, "endpoint_url")});
  if (urls.empty()) {
    throw Error(
        "no S3 endpoint. Give one on the command line, in AWS_ENDPOINT_URL or "
        "as endpoint_url of profile " +
        profile + " in " + settings_file);
  }
  config.endpoints = FindEndpoints(urls);
  config.paths = PathsTo(config.endpoints);

  // Whoever asks for a profile wants its keys, and not those of the
  // environment.
  const Settings keys = LoadKeys(
      /*may_use_environment=*/profile_option.empty(), profile, key_file);
  config.access_key = ValueOf(keys, "aws_access_key_id");
  config.secret_key = ValueOf(keys, "aws_secret_access_key");
  config.session_token = ValueOf(keys, "aws_session_token");
  return config;
}

}  // namespace verbs3
