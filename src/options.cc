// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "options.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>

#include "plan.h"

namespace verbs3 {

// S3's limit for all parts but the last
static constexpr uint64_t kMinPartSize = 5 * kMib;
static constexpr uint64_t kMinBenchRequest = 4096;

std::string Usage() {
  // Wider than the code, because this is how it looks on the screen
  return StrFormat(
      R"(verbs3 - S3 over RDMA

  verbs3 check s3://bucket/prefix/               prove that RDMA works in both directions
  verbs3 cp    <file> s3://bucket/key            upload
  verbs3 cp    s3://bucket/key <file>            download
  verbs3 sync  <dir> s3://bucket/prefix/         upload a directory tree
  verbs3 bench s3://bucket/prefix/ [--compare]   memory to memory, no disk
  verbs3 --version

Connection:
  --endpoint URL     http(s)://host[:port], or a comma-separated list
  --profile NAME     AWS profile for credentials
  --region NAME      signing region (default us-east-1)
  --insecure         skip TLS certificate checks
Transfer, not for check:
  --transport T      rdma (default) or tcp. verbs3 never switches to TCP by itself.
  --threads N        worker threads, at most (default %d, or fewer if memory is short)
  --concurrency N    requests in flight per thread, at most (default 8 to 32: more for smaller
                     parts, fewer if memory is short). Small jobs get fewer of both.
  --part-size SIZE   part size for uploads, range size for downloads, request size for bench
                     (default %lluM, at least 5M, for bench 4K)
  --skip-unchanged   sync: skip files whose remote copy has the same size and is newer
  --compare          bench: run RDMA and then TCP
  --duration SEC     bench: length of each phase (default %.0f)
RDMA:
  --nics LIST        spread the work over these NICs, such as mlx5_0,mlx5_1 (default: the NIC
                     that the route to the server uses)
  --traffic-class N  RoCE traffic class, 0 to 255 (if the system doesn't set one)
  --dc-key KEY       must match the server's (default 0x%x)
Output:
  -v, -vv            explain the RDMA side; -vv adds full headers
  -h, --help         this text
)",
      kDefaultThreads,
      static_cast<unsigned long long>(Options().part_size / kMib),
      Options().duration, kDefaultDcKey);
}

// ---- values -----------------------------------------------------------------

uint64_t ParseSize(const std::string& text) {
  static const struct {
    const char* name;  // in lower case
    int bits;
  } kUnits[] = {{"", 0},     {"b", 0},   {"k", 10},   {"kb", 10}, {"kib", 10},
                {"m", 20},   {"mb", 20}, {"mib", 20}, {"g", 30},  {"gb", 30},
                {"gib", 30}, {"t", 40},  {"tb", 40},  {"tib", 40}};
  const auto not_a_size = [&](const std::string& why) {
    return Error("not a size: '" + text + "' (" + why + ")");
  };

  const size_t end =
      std::min(text.find_first_not_of("0123456789."), text.size());
  const std::string number = text.substr(0, end);
  const std::string unit = ToLower(text.substr(end));
  const size_t point = number.find('.');
  if (number.empty() || number.front() == '.' || number.back() == '.' ||
      point != number.rfind('.')) {
    throw not_a_size(
        "it has to be a number, with or without a unit, such as 16M");
  }
  const auto* found =
      std::find_if(std::begin(kUnits), std::end(kUnits),
                   [&](const auto& u) { return unit == u.name; });
  if (found == std::end(kUnits)) {
    throw not_a_size("there is no unit '" + text.substr(end) +
                     "', only K, M, G and T");
  }

  std::optional<uint64_t> bytes;
  if (point == number.npos) {  // exact, however large it is
    const std::optional<uint64_t> whole = ParseByteCount(number);
    if (whole &&
        *whole <= std::numeric_limits<uint64_t>::max() >> found->bits) {
      bytes = *whole << found->bits;
    }
  } else if (const double value =
                 std::ldexp(std::strtod(number.c_str(), nullptr), found->bits);
             value < std::ldexp(1.0, 64)) {
    bytes = static_cast<uint64_t>(value);
  }
  if (!bytes) {
    throw not_a_size("too large");
  }
  if (*bytes == 0) {
    throw not_a_size("less than one byte");
  }
  return *bytes;
}

static int ParseNumber(const std::string& text, int min, int max) {
  const std::optional<uint64_t> number = ParseByteCount(text);  // digits only
  if (!number || *number < static_cast<uint64_t>(min) ||
      *number > static_cast<uint64_t>(max)) {
    throw Error(StrFormat("'%s' is not a whole number from %d to %d",
                          text.c_str(), min, max));
  }
  return static_cast<int>(*number);
}

static uint32_t ParseKey(const std::string& text) {
  const bool hex = text.starts_with("0x") || text.starts_with("0X");
  const std::string digits = text.substr(hex ? 2 : 0);
  const char* const allowed = hex ? "0123456789abcdefABCDEF" : "0123456789";
  if (!digits.empty() && digits.size() <= 10 &&
      digits.find_first_not_of(allowed) == digits.npos) {
    if (const unsigned long long key =
            std::stoull(digits, nullptr, hex ? 16 : 10);
        key <= UINT32_MAX) {
      return static_cast<uint32_t>(key);
    }
  }
  throw Error("'" + text + "' is not a 32-bit key such as 0xffeeddcc");
}

static Transport ParseTransport(const std::string& text) {
  if (text != "rdma" && text != "tcp") {
    throw Error("'" + text + "' is not a transport, it has to be rdma or tcp");
  }
  return text == "rdma" ? Transport::kRdma : Transport::kTcp;
}

// ---- the tables -------------------------------------------------------------

namespace {

struct CommandInfo {
  Command command;
  const char* name;
  size_t arguments;
  const char* usage;
};
constexpr CommandInfo kCommands[] = {
    {Command::kCheck, "check", 1, "verbs3 check s3://bucket/prefix/"},
    {Command::kCp, "cp", 2,
     "verbs3 cp <file> s3://bucket/key   or   verbs3 cp s3://bucket/key "
     "<file>"},
    {Command::kSync, "sync", 2, "verbs3 sync <directory> s3://bucket/prefix/"},
    {Command::kBench, "bench", 1,
     "verbs3 bench s3://bucket/prefix/ [--compare]"},
};

enum Users : unsigned {
  kCheck = 1,
  kCp = 2,
  kSync = 4,
  kBench = 8,
  kTransfers = kCp | kSync | kBench,
  kAll = kCheck | kTransfers,
  kOnlyRdma = 16  // has no meaning for TCP
};

unsigned BitOf(Command command) {
  switch (command) {
    case Command::kCheck:
      return kCheck;
    case Command::kCp:
      return kCp;
    case Command::kSync:
      return kSync;
    case Command::kBench:
      return kBench;
    default:
      return 0;
  }
}

struct OptionInfo {
  const char* name;
  unsigned users;
  bool has_value;
  void (*set)(Options& o, const std::string& value);
};
using Text = const std::string&;
constexpr OptionInfo kOptions[] = {
    {"--endpoint", kAll, true, [](Options& o, Text v) { o.endpoint = v; }},
    {"--profile", kAll, true, [](Options& o, Text v) { o.profile = v; }},
    {"--region", kAll, true, [](Options& o, Text v) { o.region = v; }},
    {"--insecure", kAll, false, [](Options& o, Text) { o.insecure = true; }},
    {"--transport", kTransfers, true,
     [](Options& o, Text v) { o.transport = ParseTransport(v); }},
    {"--threads", kTransfers, true,
     [](Options& o, Text v) { o.threads = ParseNumber(v, 1, 1024); }},
    {"--concurrency", kTransfers, true,
     [](Options& o, Text v) { o.concurrency = ParseNumber(v, 1, 1024); }},
    {"--part-size", kTransfers, true,
     [](Options& o, Text v) { o.part_size = ParseSize(v); }},
    {"--skip-unchanged", kSync, false,
     [](Options& o, Text) { o.skip_unchanged = true; }},
    {"--compare", kBench, false, [](Options& o, Text) { o.compare = true; }},
    {"--duration", kBench, true,
     [](Options& o, Text v) { o.duration = ParseNumber(v, 1, 86400); }},
    {"--nics", kAll, true, [](Options& o, Text v) { o.nics = v; }},
    {"--traffic-class", kAll | kOnlyRdma, true,
     [](Options& o, Text v) {
       o.rdma_settings.traffic_class = ParseNumber(v, 0, 255);
     }},
    {"--dc-key", kAll | kOnlyRdma, true,
     [](Options& o, Text v) { o.rdma_settings.dc_key = ParseKey(v); }},
    {"-v", kAll, false,
     [](Options& o, Text) { o.verbose = std::max(o.verbose, 1); }},
    {"-vv", kAll, false, [](Options& o, Text) { o.verbose = 2; }},
};

const OptionInfo& OptionNamed(const std::string& name) {
  for (const OptionInfo& info : kOptions) {
    if (name == info.name) {
      return info;
    }
  }
  throw Error("unknown option " + name);
}

void CheckCombination(const Options& o, const CommandInfo& command,
                      const std::vector<const OptionInfo*>& given) {
  for (const OptionInfo* option : given) {
    if (!(option->users & BitOf(o.command))) {
      throw Error(std::string(option->name) + " is not an option of " +
                  command.name);
    }
    if ((option->users & kOnlyRdma) && !o.UsesRdma()) {
      throw Error(std::string(option->name) +
                  " is only for RDMA, so --transport tcp contradicts it");
    }
  }
  if (o.args.size() != command.arguments) {
    throw Error(std::string("usage: ") + command.usage);
  }
  if (o.compare && o.transport == Transport::kTcp) {
    throw Error(
        "--compare runs both RDMA and TCP, so --transport tcp contradicts it");
  }
  if (o.command == Command::kBench && o.part_size < kMinBenchRequest) {
    throw Error("--part-size has to be at least 4 KiB for bench");
  }
  if (o.command != Command::kBench && o.part_size < kMinPartSize) {
    throw Error("--part-size: S3 needs parts of at least 5 MiB");
  }
  if (o.part_size > kMaxTokenBytes) {
    throw Error("--part-size can be at most 4 GiB - 64 KiB");
  }
}

}  // namespace

namespace {

// The value of the option at arguments[i], or "" if it takes none. If the value
// is the next argument, moves i there.
std::string ReadValue(const std::vector<std::string>& arguments, size_t& i,
                      const OptionInfo& option, size_t equals) {
  const std::string& argument = arguments[i];
  const bool attached = equals != argument.npos;
  if (!option.has_value) {
    if (attached) {
      throw Error(
          std::string(option.name) +
          " takes no value: it is on if it is there, and off if it isn't");
    }
    return "";
  }
  std::string value;
  if (attached) {
    value = argument.substr(equals + 1);
  } else if (i + 1 < arguments.size() && !arguments[i + 1].starts_with("--")) {
    value = arguments[++i];
  }
  if (value.empty()) {
    throw Error(std::string(option.name) + " needs a value");
  }
  return value;
}

// Stores the option at arguments[i], and moves i to the last argument that
// belongs to it
const OptionInfo& ReadOption(const std::vector<std::string>& arguments,
                             size_t& i, Options& o) {
  const std::string& argument = arguments[i];
  const size_t equals =
      argument.starts_with("--") ? argument.find('=') : argument.npos;
  const std::string name = argument.substr(0, equals);
  const OptionInfo& option = OptionNamed(name);
  const std::string value = ReadValue(arguments, i, option, equals);
  try {
    option.set(o, value);
  } catch (const Error& e) {
    throw Error(std::string(option.name) + ": " + e.what());
  }
  return option;
}

}  // namespace

Options ParseArguments(const std::vector<std::string>& arguments) {
  Options o;
  std::vector<const OptionInfo*> given;
  std::vector<std::string> words;
  for (size_t i = 0; i < arguments.size(); i++) {
    const std::string& argument = arguments[i];
    if (argument == "-h" || argument == "--help" || argument == "--version") {
      o.command = argument == "--version" ? Command::kVersion : Command::kHelp;
      return o;
    }
    if (argument.size() < 2 || argument[0] != '-') {
      words.push_back(argument);
    } else {
      given.push_back(&ReadOption(arguments, i, o));
    }
  }

  if (words.empty()) {
    return o;
  }
  if (words[0] == "help" || words[0] == "version") {
    o.command = words[0] == "help" ? Command::kHelp : Command::kVersion;
    return o;
  }
  for (const CommandInfo& command : kCommands) {
    if (words[0] == command.name) {
      o.command = command.command;
      o.args.assign(words.begin() + 1, words.end());
      CheckCombination(o, command, given);
      return o;
    }
  }
  o.args = words;
  return o;
}

}  // namespace verbs3
