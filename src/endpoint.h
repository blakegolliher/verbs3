// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the servers are.
#ifndef VERBS3_ENDPOINT_H_
#define VERBS3_ENDPOINT_H_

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
  // Which NIC to use: an index of Session::nics(). S3Connection doesn't look at
  // it.
  size_t nic = 0;
  // The local IPv4 address that connections have to use. Empty means any.
  std::string source;
};

// Returns the endpoints of a comma-separated list of URLs, with the addresses
// that their names have now. Throws Error.
std::vector<Endpoint> FindEndpoints(const std::string& urls);

// Returns the paths to all addresses: the first address of each endpoint, then
// the second of each, and so on.
std::vector<Path> PathsTo(const std::vector<Endpoint>& endpoints);

}  // namespace verbs3

#endif  // VERBS3_ENDPOINT_H_
