// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The form in which a request goes over the wire. What is signed must be what
// is sent, so the URL, the headers and the signature are made in one place.
#ifndef VERBS3_WIRE_REQUEST_H_
#define VERBS3_WIRE_REQUEST_H_

#include <string>

#include "endpoint.h"
#include "s3_config.h"
#include "s3_message.h"
#include "signing.h"
#include "util.h"

namespace verbs3 {

struct WireRequest {
  std::string url;
  // All that have to be sent, with the signature. The names are in lower case.
  StringMap headers;
};

// Returns the signed request, which is valid for some minutes. `signer` signs
// for the user of the configuration, and `endpoint` belongs to that, too.
// Throws Error.
WireRequest SignRequest(const S3Request& request, const S3Config& config,
                        const Endpoint& endpoint, Signer& signer);

}  // namespace verbs3

#endif  // VERBS3_WIRE_REQUEST_H_
