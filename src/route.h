// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Which NIC serves which connection.
//
// A connection uses the same NIC for its HTTP requests and for RDMA. That
// matters for safety: within one NIC, the HTTP reply can't become visible in
// memory before the RDMA data that came before it. Between two NICs, nothing
// guarantees that order. So every connection is bound to the IP address of its
// NIC, and S3Connection checks that it really has it.
//
// That is an address and not a cable. The routing policy of the system can send
// packets with this address out through another port, and a bond decides by
// itself which of its ports it uses. No program can see that from here.
#ifndef VERBS3_ROUTE_H_
#define VERBS3_ROUTE_H_

#include <functional>
#include <string>
#include <vector>

#include "nic.h"
#include "s3_config.h"

namespace verbs3 {

// Returns the NICs of a comma-separated list of names, such as "mlx5_1", and
// IPv4 addresses. Throws Error if one of them is unknown, if it could mean more
// than one address, or if two of them are the same.
std::vector<Nic> NicsNamed(const std::string& list,
                           const std::vector<Nic>& available);

// Returns the paths to every server through every NIC. `servers` are paths
// without a NIC. Any number of connections that take the result in order is
// spread evenly.
std::vector<Path> PathsThrough(const std::vector<Nic>& nics,
                               const std::vector<Path>& servers);

// The NICs that connections use, and their paths.
struct Routes {
  std::vector<Nic> nics;
  // Path::nic is an index of `nics`.
  std::vector<Path> paths;
};

// Returns the way that the system would take to each server, and the NICs that
// this uses. `servers` are paths without a NIC. `local_address` returns the
// address that the system would use for a server, see LocalAddressFor(). Throws
// Error if one of the ways doesn't start at an RDMA NIC.
Routes FollowRoutes(
    const std::vector<Path>& servers, const std::vector<Nic>& available,
    const std::function<std::string(const std::string&)>& local_address);

}  // namespace verbs3

#endif  // VERBS3_ROUTE_H_
