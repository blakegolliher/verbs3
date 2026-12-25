// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
//
// The command line: what it means, and what is refused.
#include "options.h"

#include <cstdint>
#include <string>
#include <vector>

#include "protocol.h"
#include "support/testing.h"

namespace verbs3 {
namespace {

constexpr uint64_t kKib = 1024;
constexpr uint64_t kMib = 1024 * kKib;
constexpr uint64_t kGib = 1024 * kMib;

// ---- Sizes ----

constexpr const char* kNoSizes[] = {"",
                                    " ",
                                    "M",
                                    "MiB",
                                    ".",
                                    ".M",
                                    "-1",
                                    "-1M",
                                    "+5M",
                                    "0",
                                    "0M",
                                    "0.0G",
                                    "0.0001K",
                                    "nan",
                                    "inf",
                                    "infinity",
                                    "NaN",
                                    "1e3",
                                    "1e3M",
                                    "0x10",
                                    "0x10M",
                                    "1..5M",
                                    "1.5.0M",
                                    "1,5M",
                                    " 5M",
                                    "5M ",
                                    "5 M",
                                    "5M5",
                                    "18446744073709551616",
                                    "16777216T",
                                    "99999999999999999999T",
                                    "1e999"};

TEST(SizesHaveBinaryUnits) {
  const struct {
    const char* text;
    uint64_t bytes;
  } cases[] = {{"1", 1},
               {"5242880", 5 * kMib},
               {"5242880B", 5 * kMib},
               {"7b", 7},
               {"16K", 16 * kKib},
               {"16k", 16 * kKib},
               {"16KB", 16 * kKib},
               {"16KiB", 16 * kKib},
               {"16kib", 16 * kKib},
               {"16M", 16 * kMib},
               {"16m", 16 * kMib},
               {"16mb", 16 * kMib},
               {"16MiB", 16 * kMib},
               {"16MIB", 16 * kMib},
               {"4G", 4 * kGib},
               {"4GiB", 4 * kGib},
               {"2T", 2048 * kGib},
               {"1.5M", 3 * kMib / 2},
               {"0.5GiB", 512 * kMib},
               {"1.0", 1},
               {"0.001K", 1},  // Whole bytes, rounded down.
               {"007", 7},
               {"18446744073709551615", UINT64_MAX},
               {"9007199254740993", 9007199254740993},  // More than a double.
               {"16777215T", 16777215 * (1024 * kGib)}};
  for (const auto& test_case : cases) {
    uint64_t bytes = 0;
    EXPECT_EQ(testing::ErrorOf([&] { bytes = ParseSize(test_case.text); }), "");
    EXPECT_EQ(bytes, test_case.bytes);
  }
}

TEST(OtherSizesAreRefused) {
  const std::string digits(400, '9');
  EXPECT_ERROR(ParseSize(digits), "too large");
  EXPECT_ERROR(ParseSize(digits + ".5M"), "too large");
  EXPECT_ERROR(ParseSize("0." + std::string(400, '0') + "1M"),
               "less than one byte");
  for (const char* text : kNoSizes) {
    EXPECT_ERROR(ParseSize(text), "not a size");
  }
  for (const char* text : {"16x", "5242880q", "16MM", "16iB", "16Mi", "16P"}) {
    EXPECT_ERROR(ParseSize(text), "unit");
  }
}

// ---- Options ----

// These two have a command with its arguments, so that only `more` can be
// wrong.
Options ParseCp(std::vector<std::string> more) {
  more.insert(more.begin(), {"cp", "file", "s3://bucket/key"});
  return ParseArguments(more);
}
Options ParseBench(std::vector<std::string> more) {
  more.insert(more.begin(), {"bench", "s3://bucket/"});
  return ParseArguments(more);
}

TEST(DefaultsAreThoseOfTheHelp) {
  const Options options = ParseCp({});
  EXPECT(options.command == Command::kCp);
  EXPECT(options.arguments ==
         (std::vector<std::string>{"file", "s3://bucket/key"}));
  EXPECT_EQ(options.threads, 0);
  EXPECT_EQ(options.concurrency, 0);
  EXPECT_EQ(options.part_size, 128 * kMib);
  EXPECT(options.transport == Transport::kRdma);
  EXPECT(options.UsesRdma());
  EXPECT(!options.compare);
  EXPECT(!options.skip_unchanged);
  EXPECT(!options.insecure);
  EXPECT_EQ(options.duration, 10);
  EXPECT_EQ(options.verbose, 0);
  const std::string help = Usage();
  for (const char* part : {"default 8", "default 128M", "default 10",
                           "default us-east-1", "default 0xffeeddcc"}) {
    EXPECT(help.find(part) != std::string::npos);
  }
}

TEST(ValuesFollowOrAreAttached) {
  const Options apart =
      ParseCp({"--threads", "3", "--part-size", "6M", "--endpoint", "http://a",
               "--dc-key", "0x10", "--traffic-class", "106"});
  const Options attached =
      ParseCp({"--threads=3", "--part-size=6M", "--endpoint=http://a",
               "--dc-key=16", "--traffic-class=106"});
  for (const Options& options : {apart, attached}) {
    EXPECT_EQ(options.threads, 3);
    EXPECT_EQ(options.part_size, 6 * kMib);
    EXPECT_EQ(options.endpoints, "http://a");
    EXPECT_EQ(options.rdma_settings.dc_key, 16U);
    EXPECT_EQ(options.rdma_settings.traffic_class.value_or(-1), 106);
  }
  EXPECT_EQ(ParseCp({"--endpoint=http://a/?b=c"}).endpoints, "http://a/?b=c");
}

TEST(OptionsCanBeAnywhere) {
  const Options options =
      ParseArguments({"--insecure", "cp", "-v", "file", "--threads", "2",
                      "s3://bucket/key", "--region=x"});
  EXPECT(options.command == Command::kCp);
  EXPECT_EQ(options.arguments.size(), 2U);
  EXPECT(options.insecure);
  EXPECT_EQ(options.verbose, 1);
  EXPECT_EQ(options.region, "x");
  EXPECT_EQ(ParseCp({"--threads=2", "--threads=5"}).threads, 5);
  EXPECT_EQ(ParseCp({"-vv", "-v"}).verbose, 2);
}

TEST(MissingValuesAreNoticed) {
  for (const char* name : {"--endpoint", "--profile", "--region", "--transport",
                           "--threads", "--concurrency", "--part-size",
                           "--nics", "--traffic-class", "--dc-key"}) {
    const std::string option = name;
    EXPECT_ERROR(ParseCp({option}), option + " needs a value");
    EXPECT_ERROR(ParseCp({option, "--insecure"}), option + " needs a value");
    EXPECT_ERROR(ParseCp({option + "="}), option + " needs a value");
    EXPECT_ERROR(ParseCp({option, ""}), option + " needs a value");
  }
}

TEST(SwitchesTakeNoValue) {
  for (const char* value : {"=false", "=true", "=0", "="}) {
    EXPECT_ERROR(ParseArguments({"sync", "d", "s3://b/",
                                 std::string("--skip-unchanged") + value}),
                 "--skip-unchanged takes no value");
    EXPECT_ERROR(ParseBench({std::string("--compare") + value}),
                 "--compare takes no value");
    EXPECT_ERROR(ParseCp({std::string("--insecure") + value}),
                 "--insecure takes no value");
  }
}

TEST(NumbersHaveLimits) {
  for (const char* option : {"--threads=", "--concurrency="}) {
    for (const char* value : {"0", "-1", "1025", "1.5", "x", "5x", " 5", "+5",
                              "0x5", "99999999999999999999"}) {
      EXPECT_ERROR(ParseCp({std::string(option) + value}), "from 1 to 1024");
    }
    ParseCp({std::string(option) + "1"});
    ParseCp({std::string(option) + "1024"});
  }
  EXPECT_ERROR(ParseBench({"--duration=0"}), "from 1 to 86400");
  EXPECT_ERROR(ParseBench({"--duration=1.5"}), "from 1 to 86400");
  EXPECT_ERROR(ParseCp({"--traffic-class=256"}), "from 0 to 255");
  for (const char* key :
       {"", "x", "0x", "-1", "0x1ffffffff", "4294967296", "0xffeeddccz"}) {
    EXPECT_ERROR(ParseCp({std::string("--dc-key=") + key}), "--dc-key");
  }
  EXPECT_EQ(ParseCp({"--dc-key=0xFFFFFFFF"}).rdma_settings.dc_key, UINT32_MAX);
  EXPECT_ERROR(ParseCp({"--transport=udp"}), "rdma or tcp");
}

TEST(OptionsOfOtherCommandsAreRefused) {
  const struct {
    std::vector<std::string> command;
    std::vector<std::string> wrong;
  } cases[] = {{{"cp", "a", "s3://b/c"},
                {"--skip-unchanged", "--compare", "--duration=5"}},
               {{"sync", "a", "s3://b/c"}, {"--compare", "--duration=5"}},
               {{"bench", "s3://b/c"}, {"--skip-unchanged"}},
               {{"check", "s3://b/c"},
                {"--skip-unchanged", "--compare", "--duration=5", "--threads=2",
                 "--concurrency=2", "--part-size=8M", "--transport=tcp"}}};
  for (const auto& test_case : cases) {
    EXPECT_EQ(testing::ErrorOf([&] { ParseArguments(test_case.command); }), "");
    for (const std::string& option : test_case.wrong) {
      std::vector<std::string> arguments = test_case.command;
      arguments.insert(arguments.begin(), option);  // Before the command.
      const std::string name = option.substr(0, option.find('='));
      EXPECT_ERROR(ParseArguments(arguments),
                   name + " is not an option of " + test_case.command.front());
    }
  }
  EXPECT(ParseArguments({"sync", "a", "s3://b/", "--skip-unchanged"})
             .skip_unchanged);
  const Options bench = ParseBench({"--compare", "--duration=5"});
  EXPECT(bench.compare);
  EXPECT_EQ(bench.duration, 5);
}

TEST(ContradictionsAreRefused) {
  EXPECT_ERROR(ParseBench({"--compare", "--transport=tcp"}), "--compare");
  EXPECT_ERROR(ParseBench({"--transport", "tcp", "--compare"}), "--compare");
  EXPECT(ParseBench({"--compare", "--transport=rdma"}).UsesRdma());
  EXPECT(ParseBench({"--compare", "--transport=tcp", "--transport=rdma"})
             .UsesRdma());
  EXPECT(!ParseBench({"--transport=tcp"}).UsesRdma());

  // They would do nothing with TCP.
  for (const char* option : {"--traffic-class=105", "--dc-key=0x1"}) {
    EXPECT_ERROR(ParseCp({"--transport=tcp", option}), "only for RDMA");
    EXPECT_ERROR(ParseCp({option, "--transport=tcp"}), "only for RDMA");
    EXPECT(ParseCp({option}).UsesRdma());
    EXPECT(ParseBench({option, "--compare"}).UsesRdma());
  }
  EXPECT_EQ(ParseCp({"--transport=tcp", "--nics=mlx5_0"}).nics, "mlx5_0");
}

TEST(PartSizesFitTheCommand) {
  EXPECT_ERROR(ParseCp({"--part-size=5242879"}), "at least 5 MiB");
  EXPECT_ERROR(ParseArguments({"sync", "a", "s3://b/", "--part-size=4M"}),
               "at least 5 MiB");
  EXPECT_EQ(ParseCp({"--part-size=5M"}).part_size, 5 * kMib);
  // The last one counts, and only that.
  EXPECT_EQ(ParseCp({"--part-size=1M", "--part-size=8M"}).part_size, 8 * kMib);
  EXPECT_ERROR(ParseBench({"--part-size=4095"}), "at least 4 KiB");
  EXPECT_EQ(ParseBench({"--part-size=4K"}).part_size, 4 * kKib);
  EXPECT_EQ(ParseCp({"--part-size=4294901760"}).part_size, kMaxTokenBytes);
  for (const char* size : {"4G", "4294901761", "16777215T"}) {
    EXPECT_ERROR(ParseCp({std::string("--part-size=") + size}),
                 "at most 4 GiB - 64 KiB");
    EXPECT_ERROR(ParseBench({std::string("--part-size=") + size}),
                 "at most 4 GiB - 64 KiB");
  }
}

TEST(CommandsAndTheirArguments) {
  EXPECT(ParseArguments({}).command == Command::kNone);
  EXPECT(ParseArguments({"copy", "a", "b"}).command == Command::kNone);
  for (const char* help : {"help", "--help", "-h"}) {
    EXPECT(ParseArguments({help}).command == Command::kHelp);
  }
  EXPECT(ParseArguments({"cp", "--help"}).command == Command::kHelp);
  EXPECT(ParseArguments({"version"}).command == Command::kVersion);
  EXPECT(ParseArguments({"--version"}).command == Command::kVersion);
  EXPECT_ERROR(ParseArguments({"cp", "a"}), "usage: verbs3 cp");
  EXPECT_ERROR(ParseArguments({"cp", "a", "s3://b/c", "d"}),
               "usage: verbs3 cp");
  EXPECT_ERROR(ParseArguments({"sync", "a"}), "usage: verbs3 sync");
  EXPECT_ERROR(ParseArguments({"bench"}), "usage: verbs3 bench");
  EXPECT_ERROR(ParseArguments({"check", "s3://a/", "s3://b/"}),
               "usage: verbs3 check");
  for (const char* unknown : {"--thread=5", "-x", "--", "-vvv", "-v=1"}) {
    EXPECT_ERROR(ParseCp({unknown}), "unknown option");
  }
  EXPECT_EQ(ParseCp({}).arguments.size(), 2U);
  EXPECT(ParseArguments({"cp", "-", "s3://b/c"}).arguments.front() == "-");
}

}  // namespace
}  // namespace verbs3
