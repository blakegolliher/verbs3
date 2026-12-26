// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "options.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "nic.h"
#include "plan.h"
#include "protocol.h"
#include "util.h"

namespace verbs3 {
namespace {

// A new option needs a member of Options, which has its default, a line in
// kUsage, and an element of kOptions, which says who has it and how its value
// is read. What it can't be combined with belongs in CheckOptions().

// A limit of S3 for all parts but the last.
constexpr uint64_t kMinPartSize = 5 * kMib;
constexpr uint64_t kMinBenchRequestSize = 4096;

// More than any machine needs. They only keep mistakes from doing harm.
constexpr int kMaxThreads = 1024;
constexpr int kMaxConcurrency = 1024;
constexpr int kMaxDurationSeconds = 24 * 60 * 60;

// The format of Usage(). The lines are longer than those of the code, because
// this is how it looks on the screen.
constexpr char kUsage[] =
    R"(verbs3 - S3 over RDMA

  verbs3 check s3://bucket/prefix/               prove that RDMA works in both directions
  verbs3 cp    <file> s3://bucket/key            upload
  verbs3 cp    s3://bucket/key <file>            download
  verbs3 sync  <dir> s3://bucket/prefix/         upload a directory tree
  verbs3 bench s3://bucket/prefix/ [--compare]   memory to memory, no disk
  verbs3 --version

Connection:
  --endpoint URL     http(s)://host[:port], or a comma-separated list
  --profile NAME     AWS profile for credentials, endpoint and region
  --region NAME      signing region (default: AWS_REGION, that of the profile, or us-east-1)
  --insecure         skip TLS certificate checks
Transfer, not for check:
  --transport T      rdma (default) or tcp. verbs3 never switches to TCP by itself.
  --threads N        worker threads, at most (default %d, or fewer if memory is short)
  --concurrency N    requests in flight per thread, at most (default 8 to 32: more for smaller
                     parts, fewer if memory is short). Small jobs get fewer of both.
  --part-size SIZE   part size for uploads, range size for downloads, request size for bench
                     (default %s, at least 5M, for bench 4K)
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
)";

// ---- Values -----------------------------------------------------------------

// Returns the error for a size that makes no sense.
Error SizeError(const std::string& text, const std::string& reason) {
  return Error("not a size: '" + text + "' (" + reason + ")");
}

// Returns by how many bits a unit shifts a number: 10 for "K", 20 for "M" and
// so on. Returns nothing if there is no such unit.
std::optional<int> ShiftOf(const std::string& unit) {
  struct Unit {
    // In lower case.
    const char* name;
    int shift;
  };
  constexpr Unit kUnits[] = {{"", 0},     {"b", 0},   {"k", 10},   {"kb", 10},
                             {"kib", 10}, {"m", 20},  {"mb", 20},  {"mib", 20},
                             {"g", 30},   {"gb", 30}, {"gib", 30}, {"t", 40},
                             {"tb", 40},  {"tib", 40}};
  const std::string name = ToLower(unit);
  const Unit* const found =
      std::find_if(std::begin(kUnits), std::end(kUnits),
                   [&name](const Unit& known) { return name == known.name; });
  if (found == std::end(kUnits)) {
    return std::nullopt;
  }
  return found->shift;
}

// Returns number * 2^shift, exactly. Returns nothing if that is too large.
std::optional<uint64_t> ShiftInteger(const std::string& number, int shift) {
  const std::optional<uint64_t> value = ParseUint64(number);
  if (!value || *value > std::numeric_limits<uint64_t>::max() >> shift) {
    return std::nullopt;
  }
  return *value << shift;
}

// Does the same for a number with a fraction, but rounds the result down.
std::optional<uint64_t> ShiftFraction(const std::string& number, int shift) {
  const double value = std::ldexp(std::strtod(number.c_str(), nullptr), shift);
  if (value >= std::ldexp(1.0, 64)) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(value);
}

// Returns the number. Throws Error if the text is none from `min` to `max`.
int ParseNumber(const std::string& text, int min, int max) {
  const std::optional<int> number = ParseInt(text, min, max);
  if (!number) {
    throw Error(StrFormat("'%s' is not a whole number from %d to %d",
                          text.c_str(), min, max));
  }
  return *number;
}

// Returns the DC key, which can be decimal or hexadecimal. Throws Error.
uint32_t ParseKey(const std::string& text) {
  const bool is_hex = text.starts_with("0x") || text.starts_with("0X");
  const char* const begin = text.data() + (is_hex ? 2 : 0);
  const char* const end = text.data() + text.size();
  uint32_t key = 0;
  const auto [stop, error] = std::from_chars(begin, end, key, is_hex ? 16 : 10);
  if (error != std::errc() || stop != end) {
    throw Error("'" + text + "' is not a 32-bit key such as 0xffeeddcc");
  }
  return key;
}

// Returns the transport with this name. Throws Error.
Transport ParseTransport(const std::string& text) {
  if (text == "rdma") {
    return Transport::kRdma;
  }
  if (text == "tcp") {
    return Transport::kTcp;
  }
  throw Error("'" + text + "' is not a transport, it has to be rdma or tcp");
}

// ---- The tables -------------------------------------------------------------

// A command that does something with a bucket.
struct CommandInfo {
  Command command = Command::kNone;
  const char* name = "";
  size_t argument_count = 0;
  const char* usage = "";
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

// Returns the element of kCommands with this name, or null if there is none.
const CommandInfo* FindCommand(const std::string& name) {
  const CommandInfo* const found = std::find_if(
      std::begin(kCommands), std::end(kCommands),
      [&name](const CommandInfo& command) { return name == command.name; });
  return found == std::end(kCommands) ? nullptr : found;
}

// Returns what a word asks for if that is only information about verbs3, or
// nothing for any other word.
std::optional<Command> InformationCommand(const std::string& word) {
  if (word == "help" || word == "--help" || word == "-h") {
    return Command::kHelp;
  }
  if (word == "version" || word == "--version") {
    return Command::kVersion;
  }
  return std::nullopt;
}

// Has one bit for each command.
using CommandSet = uint32_t;

// Returns the set with only this command.
constexpr CommandSet SetOf(Command command) {
  return CommandSet{1} << static_cast<int>(command);
}

constexpr CommandSet kSyncOnly = SetOf(Command::kSync);
constexpr CommandSet kBenchOnly = SetOf(Command::kBench);
constexpr CommandSet kTransfers = SetOf(Command::kCp) | kSyncOnly | kBenchOnly;
constexpr CommandSet kAll = SetOf(Command::kCheck) | kTransfers;

// An option, and what to do with it.
struct OptionInfo {
  const char* name = "";
  // The commands that have it.
  CommandSet commands = kAll;
  // True if it has no meaning for TCP.
  bool is_only_for_rdma = false;
  bool has_value = true;
  // Stores the value, which is empty if there is none. Throws Error.
  void (*store)(Options& options, const std::string& value) = nullptr;
};

constexpr OptionInfo kOptions[] = {
    {.name = "--endpoint",
     .store = [](Options& options,
                 const std::string& value) { options.endpoints = value; }},
    {.name = "--profile",
     .store = [](Options& options,
                 const std::string& value) { options.profile = value; }},
    {.name = "--region",
     .store = [](Options& options,
                 const std::string& value) { options.region = value; }},
    {.name = "--insecure",
     .has_value = false,
     .store = [](Options& options,
                 const std::string& /*value*/) { options.insecure = true; }},
    {.name = "--transport",
     .commands = kTransfers,
     .store =
         [](Options& options, const std::string& value) {
           options.transport = ParseTransport(value);
         }},
    {.name = "--threads",
     .commands = kTransfers,
     .store =
         [](Options& options, const std::string& value) {
           options.threads = ParseNumber(value, 1, kMaxThreads);
         }},
    {.name = "--concurrency",
     .commands = kTransfers,
     .store =
         [](Options& options, const std::string& value) {
           options.concurrency = ParseNumber(value, 1, kMaxConcurrency);
         }},
    {.name = "--part-size",
     .commands = kTransfers,
     .store =
         [](Options& options, const std::string& value) {
           options.part_size = ParseSize(value);
         }},
    {.name = "--skip-unchanged",
     .commands = kSyncOnly,
     .has_value = false,
     .store =
         [](Options& options, const std::string& /*value*/) {
           options.skip_unchanged = true;
         }},
    {.name = "--compare",
     .commands = kBenchOnly,
     .has_value = false,
     .store = [](Options& options,
                 const std::string& /*value*/) { options.compare = true; }},
    {.name = "--duration",
     .commands = kBenchOnly,
     .store =
         [](Options& options, const std::string& value) {
           options.duration = ParseNumber(value, 1, kMaxDurationSeconds);
         }},
    {.name = "--nics",
     .store = [](Options& options,
                 const std::string& value) { options.nics = value; }},
    {.name = "--traffic-class",
     .is_only_for_rdma = true,
     .store =
         [](Options& options, const std::string& value) {
           options.rdma_settings.traffic_class =
               ParseNumber(value, 0, kMaxTrafficClass);
         }},
    {.name = "--dc-key",
     .is_only_for_rdma = true,
     .store =
         [](Options& options, const std::string& value) {
           options.rdma_settings.dc_key = ParseKey(value);
         }},
    {.name = "-v",
     .has_value = false,
     .store =
         [](Options& options, const std::string& /*value*/) {
           options.verbosity = std::max(options.verbosity, 1);
         }},
    {.name = "-vv",
     .has_value = false,
     .store = [](Options& options,
                 const std::string& /*value*/) { options.verbosity = 2; }},
};

// Returns the element of kOptions with this name. Throws Error if there is
// none.
const OptionInfo& FindOption(const std::string& name) {
  const auto* const found = std::find_if(
      std::begin(kOptions), std::end(kOptions),
      [&name](const OptionInfo& option) { return name == option.name; });
  if (found == std::end(kOptions)) {
    throw Error("unknown option " + name);
  }
  return *found;
}

// ---- Reading the arguments --------------------------------------------------

// Hands out the arguments one after the other.
class ArgumentReader {
 public:
  // The arguments must outlive this.
  explicit ArgumentReader(const std::vector<std::string>* arguments)
      : next_(arguments->begin()), end_(arguments->end()) {}
  ArgumentReader(const ArgumentReader&) = delete;
  ArgumentReader& operator=(const ArgumentReader&) = delete;

  // Returns true if there is no argument left.
  bool IsAtEnd() const { return next_ == end_; }
  // Returns the next argument, which must exist, and leaves it there.
  const std::string& Peek() const { return *next_; }
  // Returns the next argument, which must exist, and moves on.
  const std::string& Take() { return *next_++; }

 private:
  std::vector<std::string>::const_iterator next_;
  const std::vector<std::string>::const_iterator end_;
};

// Returns true if this isn't a name or a value. "-" alone is a name.
bool IsOption(const std::string& argument) {
  return argument.size() > 1 && argument.front() == '-';
}

// Reads one option, with its value if it has one, and stores it. Returns its
// element of kOptions. Throws Error.
const OptionInfo& ReadOption(ArgumentReader& arguments, Options& options) {
  const std::string& argument = arguments.Take();
  const size_t equals =
      argument.starts_with("--") ? argument.find('=') : std::string::npos;
  const bool is_value_attached = equals != std::string::npos;
  const std::string name = argument.substr(0, equals);
  const OptionInfo& option = FindOption(name);
  if (is_value_attached && !option.has_value) {
    throw Error(
        name + " takes no value: it is on if it is there, and off if it isn't");
  }

  std::string value;
  if (is_value_attached) {
    value = argument.substr(equals + 1);
  } else if (option.has_value && !arguments.IsAtEnd() &&
             !arguments.Peek().starts_with("--")) {
    value = arguments.Take();
  }
  if (option.has_value && value.empty()) {
    throw Error(name + " needs a value");
  }
  try {
    option.store(options, value);
  } catch (const Error& e) {
    throw Error(name + ": " + e.what());
  }
  return option;
}

// Throws Error if the command doesn't have an option that is there, or if that
// has no effect.
void CheckOptions(const Options& options, const CommandInfo& command,
                  const std::vector<const OptionInfo*>& given) {
  for (const OptionInfo* const option : given) {
    const std::string name = option->name;
    if ((option->commands & SetOf(command.command)) == 0) {
      throw Error(name + " is not an option of " + command.name);
    }
    if (option->is_only_for_rdma && !options.UsesRdma()) {
      throw Error(name +
                  " is only for RDMA, so --transport tcp contradicts it");
    }
  }
  if (options.compare && options.transport == Transport::kTcp) {
    throw Error(
        "--compare runs both RDMA and TCP, so --transport tcp contradicts it");
  }
}

// Throws Error if the command can't use parts of this size.
void CheckPartSize(const Options& options) {
  const bool is_bench = options.command == Command::kBench;
  if (is_bench && options.part_size < kMinBenchRequestSize) {
    throw Error("--part-size has to be at least 4 KiB for bench");
  }
  if (!is_bench && options.part_size < kMinPartSize) {
    throw Error("--part-size: S3 needs parts of at least 5 MiB");
  }
  if (options.part_size > kMaxTokenBytes) {
    throw Error(std::string("--part-size can be at most ") +
                kMaxTokenBytesText);
  }
}

}  // namespace

std::string Usage() {
  const std::string default_part_size =
      std::to_string(Options().part_size / kMib) + "M";
  return StrFormat(kUsage, kDefaultThreads, default_part_size.c_str(),
                   Options().duration, kDefaultDcKey);
}

uint64_t ParseSize(const std::string& text) {
  const size_t unit_start =
      std::min(text.find_first_not_of("0123456789."), text.size());
  const std::string number = text.substr(0, unit_start);
  const std::string unit = text.substr(unit_start);
  const size_t point = number.find('.');
  if (number.empty() || number.front() == '.' || number.back() == '.' ||
      point != number.rfind('.')) {
    throw SizeError(
        text, "it has to be a number, with or without a unit, such as 16M");
  }
  const std::optional<int> shift = ShiftOf(unit);
  if (!shift) {
    throw SizeError(text,
                    "there is no unit '" + unit + "', only K, M, G and T");
  }
  const std::optional<uint64_t> bytes = point == std::string::npos
                                            ? ShiftInteger(number, *shift)
                                            : ShiftFraction(number, *shift);
  if (!bytes) {
    throw SizeError(text, "too large");
  }
  if (*bytes == 0) {
    throw SizeError(text, "less than one byte");
  }
  return *bytes;
}

Options ParseArguments(const std::vector<std::string>& arguments) {
  Options options;
  std::vector<const OptionInfo*> given;
  std::vector<std::string> words;
  ArgumentReader reader(&arguments);
  while (!reader.IsAtEnd()) {
    if (!IsOption(reader.Peek())) {
      words.push_back(reader.Take());
      continue;
    }
    if (const auto question = InformationCommand(reader.Peek())) {
      options.command = *question;
      return options;
    }
    given.push_back(&ReadOption(reader, options));
  }

  if (words.empty()) {
    return options;
  }
  if (const auto question = InformationCommand(words.front())) {
    options.command = *question;
    return options;
  }
  const CommandInfo* const command = FindCommand(words.front());
  if (command == nullptr) {
    options.arguments = words;
    return options;
  }
  options.command = command->command;
  options.arguments.assign(words.begin() + 1, words.end());
  CheckOptions(options, *command, given);
  if (options.arguments.size() != command->argument_count) {
    throw Error(std::string("usage: ") + command->usage);
  }
  CheckPartSize(options);
  return options;
}

}  // namespace verbs3
