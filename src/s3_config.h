// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the store is, and as whom to use it.
#ifndef VERBS3_S3_CONFIG_H_
#define VERBS3_S3_CONFIG_H_

#include <string>
#include <vector>

#include "endpoint.h"

namespace verbs3 {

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
// environment and the files of the AWS CLI, "credentials" and "config". Of
// these, the first one that isn't empty counts:
//
//   profile       --profile, AWS_PROFILE, "default"
//   endpoints     --endpoint, AWS_ENDPOINT_URL_S3, AWS_ENDPOINT_URL,
//                 endpoint_url of the profile in "config"
//   region        --region, AWS_REGION, AWS_DEFAULT_REGION, region of the
//                 profile in "config", "us-east-1"
//   keys          AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY, but only without
//                 --profile, because whoever names a profile wants its keys;
//                 the profile in "credentials"
//   certificates  AWS_CA_BUNDLE, SSL_CERT_FILE, those of the system
//   "credentials" AWS_SHARED_CREDENTIALS_FILE, ~/.aws/credentials
//   "config"      AWS_CONFIG_FILE, ~/.aws/config
//
// A session token comes with its keys, from the same place. Session fills in
// the rest: `insecure`, `verbosity`, Path::nic and Path::source. Throws Error
// if there are no endpoints or keys.
S3Config LoadS3Config(const std::string& endpoints,
                      const std::string& profile_option,
                      const std::string& region);

}  // namespace verbs3

#endif  // VERBS3_S3_CONFIG_H_
