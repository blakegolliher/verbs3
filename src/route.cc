// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "route.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <numeric>
#include <string>
#include <vector>

#include "nic.h"
#include "s3_config.h"
#include "util.h"

namespace verbs3 {

namespace {

// Returns "There are: mlx5_0 (10.0.0.7), mlx5_1 (10.0.1.7)."
std::string ListOf(const std::vector<Nic>& nics) {
  if (nics.empty()) {
    return "There is no RDMA NIC with a RoCE v2 IPv4 address.";
  }
  std::string text;
  for (const Nic& nic : nics) {
    text += text.empty() ? "There are: " : ", ";
    text += nic.ibdev + " (" + nic.ipv4 + ")";
  }
  return text + ".";
}

// Returns the only NIC with this address, or null if there is none. An address
// is all that a connection can be bound to. So if two NICs have the same one,
// there is no way to choose between them, and this throws Error.
const Nic* FindAddress(const std::string& ipv4,
                       const std::vector<Nic>& available) {
  const auto has_address = [&](const Nic& nic) { return nic.ipv4 == ipv4; };
  const auto found =
      std::find_if(available.begin(), available.end(), has_address);
  if (found == available.end()) {
    return nullptr;
  }
  const auto other = std::find_if(found + 1, available.end(), has_address);
  if (other != available.end()) {
    throw Error("two RDMA NICs have the address " + ipv4 +
                ", so nothing can tell which one a connection uses: " +
                StrFormat("%s port %d (%s) and %s port %d (%s)",
                          found->ibdev.c_str(), found->port,
                          found->netdev.c_str(), other->ibdev.c_str(),
                          other->port, other->netdev.c_str()));
  }
  return &*found;
}

// Returns the NIC with this name or address. Throws Error.
const Nic& NicNamed(const std::string& name,
                    const std::vector<Nic>& available) {
  std::vector<Nic> matches;
  std::copy_if(available.begin(), available.end(), std::back_inserter(matches),
               [&](const Nic& nic) { return nic.ibdev == name; });
  if (matches.size() > 1) {
    throw Error("RDMA NIC " + name +
                " has several addresses. Give the one to use with --nics. " +
                ListOf(matches));
  }
  const Nic* const found =
      FindAddress(matches.empty() ? name : matches.front().ipv4, available);
  if (found == nullptr) {
    throw Error("--nics: '" + name +
                "' is not an RDMA NIC with a RoCE v2 address. " +
                ListOf(available));
  }
  return *found;
}

}  // namespace

std::vector<Nic> NicsNamed(const std::string& list,
                           const std::vector<Nic>& available) {
  std::vector<Nic> nics;
  for (const std::string& name : Split(list, ',')) {
    const Nic& nic = NicNamed(name, available);
    const bool is_known =
        std::any_of(nics.begin(), nics.end(), [&](const Nic& known) {
          return known.ibdev == nic.ibdev && known.port == nic.port &&
                 known.ipv4 == nic.ipv4;
        });
    if (is_known) {
      throw Error("--nics: " + nic.ibdev + " (" + nic.ipv4 +
                  ") is there twice");
    }
    nics.push_back(nic);
  }
  return nics;
}

std::vector<Path> PathsThrough(const std::vector<Nic>& nics,
                               const std::vector<Path>& servers) {
  // Taking the next server and the next NIC for every path is even, but comes
  // back to the first pair after the least common multiple of the two numbers.
  // With 2 servers and 2 NICs, that is after 2 of the 4 pairs. So then the NICs
  // are rotated by one against the servers, which starts another cycle, of
  // pairs that are all new.
  const size_t cycle = std::lcm(servers.size(), nics.size());
  std::vector<Path> paths;
  for (size_t i = 0; i < servers.size() * nics.size(); ++i) {
    Path path = servers[i % servers.size()];
    path.nic = (i + i / cycle) % nics.size();
    path.source = nics[path.nic].ipv4;
    paths.push_back(path);
  }
  return paths;
}

Routes FollowRoutes(
    const std::vector<Path>& servers, const std::vector<Nic>& available,
    const std::function<std::string(const std::string&)>& local_address) {
  Routes routes;
  std::vector<Nic>& nics = routes.nics;
  for (Path path : servers) {
    path.source = local_address(path.ip);
    const auto known =
        std::find_if(nics.begin(), nics.end(),
                     [&](const Nic& nic) { return nic.ipv4 == path.source; });
    path.nic = static_cast<size_t>(known - nics.begin());
    if (known == nics.end()) {
      const Nic* const nic = FindAddress(path.source, available);
      if (nic == nullptr) {
        throw Error("the route to " + path.ip + " starts at " + path.source +
                    ", which is not an RDMA NIC with a RoCE v2 address. " +
                    ListOf(available) + " Choose one with --nics.");
      }
      nics.push_back(*nic);
    }
    routes.paths.push_back(path);
  }
  return routes;
}

}  // namespace verbs3
