// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_config.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

#include "util.h"

namespace verbs3 {

using Settings = std::map<std::string, std::string>;

static std::string Env(const char* name) {
  const char* value = getenv(name);
  return value ? Trim(value) : "";
}

// Empty if there is no such file or section
static Settings ReadSection(const std::string& file,
                            const std::string& wanted) {
  std::ifstream in(file);
  Settings section;
  bool inside = false, group = false;
  for (std::string raw; std::getline(in, raw);) {
    const std::string line = Trim(raw);
    if (line.empty() || line[0] == '#' || line[0] == ';') {
      continue;
    }
    if (line[0] == '[') {
      inside = Trim(line.substr(1, line.find(']') - 1)) == wanted;
      group = false;
    } else if (!group || !isspace(static_cast<unsigned char>(raw[0]))) {
      // A name without a value, like "s3 =", starts a group of indented
      // settings. Those aren't the profile's own.
      const size_t eq = line.find('=');
      const std::string value =
          eq == line.npos ? "" : Trim(line.substr(eq + 1));
      group = value.empty();
      if (inside && !group) {
        section[Trim(line.substr(0, eq))] = value;
      }
    }
  }
  return section;
}

static Endpoint FindEndpoint(const std::string& url) {
  static const std::regex kFormat(
      "(https?)://([A-Za-z0-9._-]+)(:([0-9]{1,5}))?/*");
  std::smatch m;
  Endpoint e;
  if (std::regex_match(url, m, kFormat)) {
    e.tls = m[1] == "https";
    e.host = m[2];
    e.port = m[4].matched ? std::stoi(m[4]) : e.tls ? 443 : 80;
  }
  if (e.port < 1 || e.port > 65535) {
    throw Error("bad endpoint '" + url +
                "', it must look like http://host:port or https://host:port");
  }

  addrinfo hints{}, *found = nullptr;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (const int err = getaddrinfo(e.host.c_str(), nullptr, &hints, &found)) {
    throw Error("can't find an IPv4 address of " + e.host + ": " +
                gai_strerror(err));
  }
  // sorted, because DNS servers rotate their answers
  std::set<std::string> ips;
  char text[INET_ADDRSTRLEN];
  for (const addrinfo* a = found; a; a = a->ai_next) {
    ips.insert(inet_ntop(
        AF_INET, &reinterpret_cast<const sockaddr_in*>(a->ai_addr)->sin_addr,
        text, sizeof(text)));
  }
  freeaddrinfo(found);
  e.ips.assign(ips.begin(), ips.end());
  return e;
}

// The certificates that the system trusts. A static libcurl doesn't know where
// they are. Empty if they are at none of the usual places.
static std::string FindCaFile() {
  for (const char* file : {
           "/etc/ssl/certs/ca-certificates.crt",  // Debian, Ubuntu
           "/etc/pki/tls/certs/ca-bundle.crt",    // Red Hat family
           "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // Fedora
           "/etc/ssl/ca-bundle.pem",                             // SUSE
       }) {
    if (access(file, R_OK) == 0) {
      return file;
    }
  }
  return "";
}

static std::vector<Endpoint> FindEndpoints(const std::string& urls) {
  std::vector<Endpoint> endpoints;
  // the comma makes getline() see an empty last item too
  std::istringstream list(urls + ",");
  for (std::string url; std::getline(list, url, ',');) {
    endpoints.push_back(FindEndpoint(Trim(url)));
  }
  return endpoints;
}

// The first address of each endpoint, then the second of each, and so on
static std::vector<Path> PathsTo(const std::vector<Endpoint>& endpoints) {
  size_t most = 0;  // addresses of one endpoint
  for (const Endpoint& e : endpoints) {
    most = std::max(most, e.ips.size());
  }
  std::vector<Path> paths;
  for (size_t i = 0; i < most; i++) {
    for (size_t e = 0; e < endpoints.size(); e++) {
      if (i < endpoints[e].ips.size()) {
        paths.push_back({e, endpoints[e].ips[i]});
      }
    }
  }
  return paths;
}

// The keys of the environment, if there are any and no profile was asked for,
// otherwise those of the profile
static void SetKeys(S3Config& cfg, bool profile_asked_for,
                    const std::string& profile, const std::string& file) {
  Settings keys = ReadSection(file, profile);
  if (!profile_asked_for && !Env("AWS_ACCESS_KEY_ID").empty() &&
      !Env("AWS_SECRET_ACCESS_KEY").empty()) {
    keys = {{"aws_access_key_id", Env("AWS_ACCESS_KEY_ID")},
            {"aws_secret_access_key", Env("AWS_SECRET_ACCESS_KEY")},
            {"aws_session_token", Env("AWS_SESSION_TOKEN")}};
  }
  cfg.access_key = keys["aws_access_key_id"];
  cfg.secret_key = keys["aws_secret_access_key"];
  cfg.session_token = keys["aws_session_token"];
  if (cfg.access_key.empty() || cfg.secret_key.empty()) {
    throw Error("no credentials for profile " + profile + " in " + file +
                ". To set them: aws configure --profile " + profile);
  }
}

S3Config LoadS3Config(const std::string& endpoint,
                      const std::string& profile_flag,
                      const std::string& region) {
  const std::string profile =
      FirstNonEmpty({profile_flag, Env("AWS_PROFILE"), "default"});
  const std::string home = Env("HOME") + "/.aws/";
  const std::string credentials_file =
      FirstNonEmpty({Env("AWS_SHARED_CREDENTIALS_FILE"), home + "credentials"});
  const std::string config_file =
      FirstNonEmpty({Env("AWS_CONFIG_FILE"), home + "config"});
  Settings config = ReadSection(
      config_file, profile == "default" ? profile : "profile " + profile);

  S3Config cfg;
  cfg.region =
      FirstNonEmpty({region, Env("AWS_REGION"), Env("AWS_DEFAULT_REGION"),
                     config["region"], "us-east-1"});
  cfg.ca_file =
      FirstNonEmpty({Env("AWS_CA_BUNDLE"), Env("SSL_CERT_FILE"), FindCaFile()});
  const std::string urls =
      FirstNonEmpty({endpoint, Env("AWS_ENDPOINT_URL_S3"),
                     Env("AWS_ENDPOINT_URL"), config["endpoint_url"]});
  if (urls.empty()) {
    throw Error(
        "no S3 endpoint. Give one on the command line, in AWS_ENDPOINT_URL or "
        "as endpoint_url of profile " +
        profile + " in " + config_file);
  }
  cfg.endpoints = FindEndpoints(urls);
  cfg.paths = PathsTo(cfg.endpoints);
  SetKeys(cfg, !profile_flag.empty(), profile, credentials_file);
  return cfg;
}

}  // namespace verbs3
