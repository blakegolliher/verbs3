// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "s3_config.h"

#include <unistd.h>

#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

#include "endpoint.h"
#include "util.h"

namespace verbs3 {
namespace {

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

}  // namespace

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

  const Settings keys = LoadKeys(
      /*may_use_environment=*/profile_option.empty(), profile, key_file);
  config.access_key = ValueOf(keys, "aws_access_key_id");
  config.secret_key = ValueOf(keys, "aws_secret_access_key");
  config.session_token = ValueOf(keys, "aws_session_token");
  return config;
}

}  // namespace verbs3
