// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// Where the endpoint, the region and the keys come from.
#include "s3_config.h"

#include <cstddef>
#include <string>

#include "endpoint.h"
#include "support/fake_home.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr char kUrl[] = "http://127.0.0.1:9000";

// Writes the file with the keys.
void WriteKeys(const FakeHome& home, const std::string& content) {
  home.directory().Write(".aws/credentials", content);
}

// Writes the file with the other settings.
void WriteSettings(const FakeHome& home, const std::string& content) {
  home.directory().Write(".aws/config", content);
}

// Returns what a user gets who gives no profile and no region.
S3Config LoadWithoutOptions(const std::string& endpoints) {
  return LoadS3Config(endpoints, /*profile_option=*/"", /*region=*/"");
}

// Returns "access key/secret key/session token".
std::string KeysOf(const S3Config& config) {
  return config.access_key + "/" + config.secret_key + "/" +
         config.session_token;
}

// Returns the keys that a user with this option gets.
std::string KeysFor(const std::string& profile) {
  return KeysOf(LoadS3Config(kUrl, profile, /*region=*/""));
}

// ---- Endpoints ----

TEST(EndpointsHaveAPortAndAHostHeader) {
  const FakeHome home;
  home.SetKeys();
  const struct {
    const char* url;
    bool tls;
    int port;
    const char* host_header;
  } cases[] = {
      {"http://127.0.0.1", false, 80, "127.0.0.1"},
      {"https://127.0.0.1", true, 443, "127.0.0.1"},
      {"http://127.0.0.1:9000", false, 9000, "127.0.0.1:9000"},
      {"https://127.0.0.1:9000", true, 9000, "127.0.0.1:9000"},
      {"http://127.0.0.1:80", false, 80, "127.0.0.1"},
      {"https://127.0.0.1:443", true, 443, "127.0.0.1"},
      {"http://127.0.0.1:443", false, 443, "127.0.0.1:443"},
      {"http://127.0.0.1:65535", false, 65535, "127.0.0.1:65535"},
      {"http://127.0.0.1/", false, 80, "127.0.0.1"},
      {"http://127.0.0.1:9000//", false, 9000, "127.0.0.1:9000"},
  };
  for (const auto& test_case : cases) {
    const S3Config config = LoadWithoutOptions(test_case.url);
    EXPECT_EQ(config.endpoints.size(), 1U);
    const Endpoint& endpoint = config.endpoints.front();
    EXPECT_EQ(endpoint.host, "127.0.0.1");
    EXPECT_EQ(endpoint.tls, test_case.tls);
    EXPECT_EQ(endpoint.port, test_case.port);
    EXPECT_EQ(endpoint.Authority(), test_case.host_header);
  }
}

TEST(EverythingElseIsNoEndpoint) {
  const FakeHome home;
  for (const char* const url :
       {"127.0.0.1", "127.0.0.1:9000", "ftp://127.0.0.1", "HTTP://127.0.0.1",
        "http:/127.0.0.1", "http://", "http:///", "https://:9000",
        "http://127.0.0.1:", "http://127.0.0.1:0", "http://127.0.0.1:65536",
        "http://127.0.0.1:-1", "http://127.0.0.1:90x", "http://127.0.0.1:1:2",
        "http://127.0.0.1/bucket", "http://user@127.0.0.1", "http://[::1]:9000",
        "http://a b", "http://127.0.0.1\r\nX: y"}) {
    EXPECT_ERROR(LoadWithoutOptions(url), "bad endpoint '");
  }
  // One bad URL is enough.
  EXPECT_ERROR(LoadWithoutOptions(std::string(kUrl) + ",127.0.0.2"),
               "bad endpoint '127.0.0.2'");
}

TEST(HostWithoutAnAddressIsNamed) {
  const FakeHome home;
  // RFC 6761 guarantees that there is no such host. The dot at the end keeps
  // the resolver from trying it in the domain of this machine.
  EXPECT_ERROR(LoadWithoutOptions("http://store.invalid."),
               "can't find an IPv4 address of store.invalid.: ");
}

TEST(EveryEndpointHasAPath) {
  const FakeHome home;
  WriteKeys(home, "[default]\naws_access_key_id=a\naws_secret_access_key=s\n");
  const S3Config config = LoadWithoutOptions(
      "http://127.0.0.3:9000,https://localhost,http://127.0.0.2");
  // In the order of the user, and with the names that the user wrote.
  EXPECT_EQ(config.endpoints.size(), 3U);
  EXPECT_EQ(config.endpoints[0].host, "127.0.0.3");
  EXPECT_EQ(config.endpoints[1].host, "localhost");
  EXPECT_EQ(config.endpoints[2].host, "127.0.0.2");
  EXPECT_EQ(config.paths.size(), 3U);
  const char* const ips[] = {"127.0.0.3", "127.0.0.1", "127.0.0.2"};
  for (size_t i = 0; i < config.paths.size(); ++i) {
    EXPECT_EQ(config.paths[i].endpoint, i);
    EXPECT_EQ(config.paths[i].ip, ips[i]);
    EXPECT_EQ(config.paths[i].source, "");
  }
}

// Each source of an endpoint wins against those that were set before it.
TEST(NearestEndpointWins) {
  const FakeHome home;
  WriteKeys(home, "[default]\naws_access_key_id=a\naws_secret_access_key=s\n");
  const auto expect_host = [](const char* option, const char* host) {
    EXPECT_EQ(LoadWithoutOptions(option).endpoints.front().host, host);
  };
  EXPECT_ERROR(LoadWithoutOptions(""),
               "as endpoint_url of profile default in " +
                   home.directory().PathOf(".aws/config"));
  WriteSettings(home, "[default]\nendpoint_url = http://127.0.0.4\n");
  expect_host("", "127.0.0.4");
  home.Set("AWS_ENDPOINT_URL", "http://127.0.0.3");
  expect_host("", "127.0.0.3");
  home.Set("AWS_ENDPOINT_URL_S3", "http://127.0.0.2");
  expect_host("", "127.0.0.2");
  expect_host("http://127.0.0.1", "127.0.0.1");
  // An empty variable is like none.
  home.Set("AWS_ENDPOINT_URL_S3", " ");
  expect_host("", "127.0.0.3");
}

// ---- Regions and certificates ----

TEST(NearestRegionWins) {
  const FakeHome home;
  WriteKeys(home, "[default]\naws_access_key_id=a\naws_secret_access_key=s\n");
  const auto expect_region = [](const char* option, const char* region) {
    EXPECT_EQ(LoadS3Config(kUrl, /*profile_option=*/"", option).region, region);
  };
  expect_region("", "us-east-1");
  WriteSettings(home, "[default]\nregion = of-the-file\n");
  expect_region("", "of-the-file");
  home.Set("AWS_DEFAULT_REGION", "default-of-the-environment");
  expect_region("", "default-of-the-environment");
  home.Set("AWS_REGION", "of-the-environment");
  expect_region("", "of-the-environment");
  expect_region("of-the-option", "of-the-option");
}

TEST(NearestCertificatesWin) {
  const FakeHome home;
  WriteKeys(home, "[default]\naws_access_key_id=a\naws_secret_access_key=s\n");
  home.Set("SSL_CERT_FILE", "/of/openssl.pem");
  EXPECT_EQ(LoadWithoutOptions(kUrl).ca_file, "/of/openssl.pem");
  home.Set("AWS_CA_BUNDLE", "/of/aws.pem");
  EXPECT_EQ(LoadWithoutOptions(kUrl).ca_file, "/of/aws.pem");
}

// ---- Keys ----

constexpr char kTwoProfiles[] =
    "[default]\n"
    "aws_access_key_id = default-access\n"
    "aws_secret_access_key = default-secret\n"
    "\n"
    "[lab]\n"
    "aws_access_key_id = lab-access\n"
    "aws_secret_access_key = lab-secret\n"
    "aws_session_token = lab-token\n";

TEST(ProfileIsThatOfTheOptionOrTheEnvironment) {
  const FakeHome home;
  WriteKeys(home, kTwoProfiles);
  EXPECT_EQ(KeysFor(""), "default-access/default-secret/");
  EXPECT_EQ(KeysFor("lab"), "lab-access/lab-secret/lab-token");
  home.Set("AWS_PROFILE", "lab");
  EXPECT_EQ(KeysFor(""), "lab-access/lab-secret/lab-token");
  EXPECT_EQ(KeysFor("default"), "default-access/default-secret/");
}

TEST(KeysOfTheEnvironmentWinUnlessThereIsAnOption) {
  const FakeHome home;
  WriteKeys(home, kTwoProfiles);
  home.Set("AWS_ACCESS_KEY_ID", "access");
  home.Set("AWS_SECRET_ACCESS_KEY", "secret");
  EXPECT_EQ(KeysFor(""), "access/secret/");
  EXPECT_EQ(KeysFor("lab"), "lab-access/lab-secret/lab-token");
  home.Set("AWS_SESSION_TOKEN", "token");
  EXPECT_EQ(KeysFor(""), "access/secret/token");
  // The token belongs to the keys of the environment only.
  EXPECT_EQ(KeysFor("default"), "default-access/default-secret/");
}

TEST(KeysOfTwoSourcesAreNeverMixed) {
  const FakeHome home;
  WriteKeys(home, kTwoProfiles);
  home.Set("AWS_ACCESS_KEY_ID", "access");
  home.Set("AWS_SESSION_TOKEN", "token");
  EXPECT_EQ(KeysFor(""), "default-access/default-secret/");
}

TEST(MissingKeysAreAnError) {
  const FakeHome home;
  const std::string path = home.directory().PathOf(".aws/credentials");
  EXPECT_ERROR(KeysFor(""), "no credentials for profile default in " + path);
  WriteKeys(home,
            "[half]\naws_access_key_id = access\n"
            "[empty]\naws_access_key_id = access\naws_secret_access_key =\n");
  EXPECT_ERROR(KeysFor("half"), "no credentials for profile half in " + path);
  EXPECT_ERROR(KeysFor("empty"), "no credentials for profile empty in " + path);
  EXPECT_ERROR(KeysFor("other"), "aws configure --profile other");
}

// ---- Files ----

TEST(FilesCanBeElsewhere) {
  const FakeHome home;
  home.Set("AWS_SHARED_CREDENTIALS_FILE",
           home.directory().Write("keys", kTwoProfiles));
  home.Set("AWS_CONFIG_FILE",
           home.directory().Write("settings", "[default]\nregion = there\n"));
  EXPECT_EQ(KeysFor(""), "default-access/default-secret/");
  EXPECT_EQ(LoadWithoutOptions(kUrl).region, "there");
}

// The names of the sections differ between the two files.
TEST(ProfilesOfTheSettingsHaveAPrefix) {
  const FakeHome home;
  WriteKeys(home, kTwoProfiles);
  WriteSettings(home,
                "[default]\nregion = of-default\n"
                "[lab]\nregion = of-nobody\n"
                "[profile lab]\nregion = of-lab\n");
  EXPECT_EQ(LoadWithoutOptions(kUrl).region, "of-default");
  EXPECT_EQ(LoadS3Config(kUrl, "lab", /*region=*/"").region, "of-lab");
}

TEST(FilesAreReadLikeTheAwsCliDoes) {
  const FakeHome home;
  WriteKeys(home, kTwoProfiles);
  WriteSettings(home,
                "region = outside-of-all-sections\n"
                "# [default]\n"
                "; region = in-a-comment\n"
                "[ default ]\n"
                "output=json\n"
                "  region   =   with = sign  \n"
                "s3 =\n"
                "  region = in-a-group\n"
                "\n"
                "\tregion = in-a-group-too\n"
                "endpoint_url=http://127.0.0.2:9000\r\n"
                "no setting at all\n"
                "[default-2]\n"
                "region = of-another-section\n");
  const S3Config config = LoadWithoutOptions("");
  EXPECT_EQ(config.region, "with = sign");
  EXPECT_EQ(config.endpoints.front().Authority(), "127.0.0.2:9000");
}

}  // namespace
}  // namespace verbs3
