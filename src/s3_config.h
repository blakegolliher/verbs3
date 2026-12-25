// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the store is, and as whom to use it
#ifndef VERBS3_S3_CONFIG_H_
#define VERBS3_S3_CONFIG_H_

#include <cstddef>
#include <string>
#include <vector>

namespace verbs3 {

struct Endpoint {
  bool tls = false;
  std::string host;  // as the user wrote it
  int port = 0;
  std::vector<std::string> ips;
  std::string Authority() const {
    return port == (tls ? 443 : 80) ? host : host + ":" + std::to_string(port);
  }
};

// One way to reach a server
struct Path {
  size_t endpoint = 0;  // index into S3Config::endpoints
  std::string ip{};
  size_t nic = 0;  // for callers, not used here
  // the local IPv4 address that connections have to use, empty: any
  std::string source{};
};

struct S3Config {
  std::vector<Endpoint> endpoints;
  std::vector<Path> paths;
  std::string region;
  std::string access_key, secret_key, session_token;  // the token may be empty
  std::string ca_file;    // empty: libcurl's default
  bool insecure = false;  // don't check TLS certificates
  int verbose = 0;
};

// The arguments are the command-line flags, empty if not given. What they leave
// open comes from the environment and the files of the AWS CLI. Throws Error.
S3Config LoadS3Config(const std::string& endpoint, const std::string& profile,
                      const std::string& region);

}  // namespace verbs3

#endif  // VERBS3_S3_CONFIG_H_
