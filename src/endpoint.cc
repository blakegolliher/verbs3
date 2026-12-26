// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "endpoint.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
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

}  // namespace

std::string Endpoint::Authority() const {
  return port == DefaultPort(tls) ? host : host + ":" + std::to_string(port);
}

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

}  // namespace verbs3
