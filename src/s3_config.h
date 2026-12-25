// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the store is, and as whom to use it.
#ifndef VERBS3_S3_CONFIG_H_
#define VERBS3_S3_CONFIG_H_

#include <cstddef>
#include <string>
#include <vector>

namespace verbs3 {

// A server, or several behind one name.
struct Endpoint {
  bool tls = false;
  // As the user wrote it.
  std::string host;
  int port = 0;
  // The IPv4 addresses of the host.
  std::vector<std::string> ips;

  // Returns the value of the Host header.
  std::string Authority() const;
};

// One way to reach a server.
struct Path {
  // An index of S3Config::endpoints.
  size_t endpoint = 0;
  std::string ip;
  // Which NIC to use, for callers. The S3 layer doesn't look at it.
  size_t nic = 0;
  // The local IPv4 address that connections have to use. Empty means any.
  std::string source;
};

// Everything that a connection needs to know.
struct S3Config {
  std::vector<Endpoint> endpoints;
  std::vector<Path> paths;
  std::string region;
  std::string access_key;
  std::string secret_key;
  // Empty unless the keys are temporary.
  std::string session_token;
  // The file with the certificates to trust. Empty means libcurl's default.
  std::string ca_file;
  // Accepts any TLS certificate.
  bool insecure = false;
  // See Options::verbosity.
  int verbosity = 0;
};

// Returns the configuration that these command-line options lead to. Each is
// empty if the user didn't give it. What they leave open comes from the
// environment and the files of the AWS CLI. Throws Error.
S3Config LoadS3Config(const std::string& endpoints,
                      const std::string& profile_option,
                      const std::string& region);

}  // namespace verbs3

#endif  // VERBS3_S3_CONFIG_H_
