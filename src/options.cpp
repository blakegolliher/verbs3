// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "options.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

#include "plan.h"

static constexpr uint64_t MIN_PART_SIZE = 5 * MIB; // S3's limit for all parts but the last
static constexpr uint64_t MIN_BENCH_REQUEST = 4096;

std::string usage()
{
    return strFormat(
        "verbs3 - S3 over RDMA\n"
        "\n"
        "  verbs3 check s3://bucket/prefix/               prove that RDMA works in both directions\n"
        "  verbs3 cp    <file> s3://bucket/key            upload\n"
        "  verbs3 cp    s3://bucket/key <file>            download\n"
        "  verbs3 sync  <dir> s3://bucket/prefix/         upload a directory tree\n"
        "  verbs3 bench s3://bucket/prefix/ [--compare]   memory to memory, no disk\n"
        "  verbs3 --version\n"
        "\n"
        "Connection:\n"
        "  --endpoint URL     http(s)://host[:port], or a comma-separated list\n"
        "  --profile NAME     AWS profile for credentials\n"
        "  --region NAME      signing region (default us-east-1)\n"
        "  --insecure         skip TLS certificate checks\n"
        "Transfer, not for check:\n"
        "  --transport T      rdma (default) or tcp. verbs3 never switches to TCP by itself.\n"
        "  --threads N        worker threads (default %d, or fewer if memory is short)\n"
        "  --concurrency N    requests in flight per thread (default: 8 to 32, more for smaller parts)\n"
        "  --part-size SIZE   part size for uploads, range size for downloads, request size for bench\n"
        "                     (default %lluM, at least 5M, for bench 4K)\n"
        "  --skip-unchanged   sync: skip files whose remote copy has the same size and is newer\n"
        "  --compare          bench: run RDMA and then TCP\n"
        "  --duration SEC     bench: length of each phase (default %.0f)\n"
        "RDMA:\n"
        "  --nics LIST        spread the work over these NICs, such as mlx5_0,mlx5_1 (default: the NIC\n"
        "                     that the route to the server uses)\n"
        "  --traffic-class N  RoCE traffic class, 0 to 255 (if the system doesn't set one)\n"
        "  --dc-key KEY       must match the server's (default 0x%x)\n"
        "Output:\n"
        "  -v, -vv            explain the RDMA side; -vv adds full headers\n"
        "  -h, --help         this text\n",
        DEFAULT_THREADS, (unsigned long long)(Options().partSize / MIB), Options().duration, DEFAULT_DC_KEY);
}

// ---- values -------------------------------------------------------------------------------------

uint64_t parseSize(const std::string& text)
{
    static const struct {
        const char* name; // in lower case
        int bits;
    } UNITS[] = {{"", 0}, {"b", 0}, {"k", 10}, {"kb", 10}, {"kib", 10}, {"m", 20}, {"mb", 20}, {"mib", 20},
                 {"g", 30}, {"gb", 30}, {"gib", 30}, {"t", 40}, {"tb", 40}, {"tib", 40}};
    const auto notASize = [&](const std::string& why) { return Error("not a size: '" + text + "' (" + why + ")"); };

    const size_t end = std::min(text.find_first_not_of("0123456789."), text.size());
    const std::string number = text.substr(0, end), unit = toLower(text.substr(end));
    const size_t point = number.find('.');
    if(number.empty() || number.front() == '.' || number.back() == '.' || point != number.rfind('.'))
        throw notASize("it has to be a number, with or without a unit, such as 16M");
    const auto* found = std::find_if(std::begin(UNITS), std::end(UNITS), [&](const auto& u) { return unit == u.name; });
    if(found == std::end(UNITS))
        throw notASize("there is no unit '" + text.substr(end) + "', only K, M, G and T");

    std::optional<uint64_t> bytes;
    if(point == number.npos) { // exact, however large it is
        const std::optional<uint64_t> whole = parseByteCount(number);
        if(whole && *whole <= std::numeric_limits<uint64_t>::max() >> found->bits)
            bytes = *whole << found->bits;
    } else if(const double value = std::ldexp(std::stod(number), found->bits); value < std::ldexp(1.0, 64)) {
        bytes = uint64_t(value);
    }
    if(!bytes)
        throw notASize("too large");
    if(*bytes == 0)
        throw notASize("less than one byte");
    return *bytes;
}

static int parseNumber(const std::string& text, int min, int max)
{
    const std::optional<uint64_t> number = parseByteCount(text); // digits only
    if(!number || *number < uint64_t(min) || *number > uint64_t(max))
        throw Error(strFormat("'%s' is not a whole number from %d to %d", text.c_str(), min, max));
    return int(*number);
}

static uint32_t parseKey(const std::string& text)
{
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    const std::string digits = text.substr(hex ? 2 : 0);
    const char* const allowed = hex ? "0123456789abcdefABCDEF" : "0123456789";
    if(!digits.empty() && digits.size() <= 10 && digits.find_first_not_of(allowed) == digits.npos)
        if(const unsigned long long key = std::stoull(digits, nullptr, hex ? 16 : 10); key <= UINT32_MAX)
            return uint32_t(key);
    throw Error("'" + text + "' is not a 32-bit key such as 0xffeeddcc");
}

static Transport parseTransport(const std::string& text)
{
    if(text != "rdma" && text != "tcp")
        throw Error("'" + text + "' is not a transport, it has to be rdma or tcp");
    return text == "rdma" ? Transport::kRdma : Transport::kTcp;
}

// ---- the tables ---------------------------------------------------------------------------------

namespace {

struct CommandInfo {
    Command command;
    const char* name;
    size_t arguments;
    const char* usage;
};
constexpr CommandInfo COMMANDS[] = {
    {Command::kCheck, "check", 1, "verbs3 check s3://bucket/prefix/"},
    {Command::kCp, "cp", 2, "verbs3 cp <file> s3://bucket/key   or   verbs3 cp s3://bucket/key <file>"},
    {Command::kSync, "sync", 2, "verbs3 sync <directory> s3://bucket/prefix/"},
    {Command::kBench, "bench", 1, "verbs3 bench s3://bucket/prefix/ [--compare]"},
};

enum Users : unsigned { CHECK = 1, CP = 2, SYNC = 4, BENCH = 8, TRANSFERS = CP | SYNC | BENCH, ALL = CHECK | TRANSFERS };

unsigned bitOf(Command command)
{
    switch(command) {
        case Command::kCheck: return CHECK;
        case Command::kCp: return CP;
        case Command::kSync: return SYNC;
        case Command::kBench: return BENCH;
        default: return 0;
    }
}

struct OptionInfo {
    const char* name;
    unsigned users;
    bool hasValue;
    void (*set)(Options& o, const std::string& value);
};
using Text = const std::string&;
constexpr OptionInfo OPTIONS[] = {
    {"--endpoint", ALL, true, [](Options& o, Text v) { o.endpoint = v; }},
    {"--profile", ALL, true, [](Options& o, Text v) { o.profile = v; }},
    {"--region", ALL, true, [](Options& o, Text v) { o.region = v; }},
    {"--insecure", ALL, false, [](Options& o, Text) { o.insecure = true; }},
    {"--transport", TRANSFERS, true, [](Options& o, Text v) { o.transport = parseTransport(v); }},
    {"--threads", TRANSFERS, true, [](Options& o, Text v) { o.threads = parseNumber(v, 1, 1024); }},
    {"--concurrency", TRANSFERS, true, [](Options& o, Text v) { o.concurrency = parseNumber(v, 1, 1024); }},
    {"--part-size", TRANSFERS, true, [](Options& o, Text v) { o.partSize = parseSize(v); }},
    {"--skip-unchanged", SYNC, false, [](Options& o, Text) { o.skipUnchanged = true; }},
    {"--compare", BENCH, false, [](Options& o, Text) { o.compare = true; }},
    {"--duration", BENCH, true, [](Options& o, Text v) { o.duration = parseNumber(v, 1, 86400); }},
    {"--nics", ALL, true, [](Options& o, Text v) { o.nics = v; }},
    {"--traffic-class", ALL, true, [](Options& o, Text v) { o.rdmaSettings.trafficClass = parseNumber(v, 0, 255); }},
    {"--dc-key", ALL, true, [](Options& o, Text v) { o.rdmaSettings.dcKey = parseKey(v); }},
    {"-v", ALL, false, [](Options& o, Text) { o.verbose = std::max(o.verbose, 1); }},
    {"-vv", ALL, false, [](Options& o, Text) { o.verbose = 2; }},
};

const OptionInfo& optionNamed(const std::string& name)
{
    for(const OptionInfo& info : OPTIONS)
        if(name == info.name)
            return info;
    throw Error("unknown option " + name);
}

void checkCombination(const Options& o, const CommandInfo& command, const std::vector<const OptionInfo*>& given)
{
    for(const OptionInfo* option : given)
        if(!(option->users & bitOf(o.command)))
            throw Error(std::string(option->name) + " is not an option of " + command.name);
    if(o.args.size() != command.arguments)
        throw Error(std::string("usage: ") + command.usage);
    if(o.compare && o.transport == Transport::kTcp)
        throw Error("--compare runs both RDMA and TCP, so --transport tcp contradicts it");
    if(o.command == Command::kBench && o.partSize < MIN_BENCH_REQUEST)
        throw Error("--part-size has to be at least 4 KiB for bench");
    if(o.command != Command::kBench && o.partSize < MIN_PART_SIZE)
        throw Error("--part-size: S3 needs parts of at least 5 MiB");
    if(o.partSize > MAX_TOKEN_BYTES)
        throw Error("--part-size can be at most 4 GiB - 64 KiB");
}

} // namespace

Options parseArguments(const std::vector<std::string>& arguments)
{
    Options o;
    std::vector<const OptionInfo*> given;
    std::vector<std::string> words;
    for(size_t i = 0; i < arguments.size(); i++) {
        const std::string& argument = arguments[i];
        if(argument == "-h" || argument == "--help" || argument == "--version") {
            o.command = argument == "--version" ? Command::kVersion : Command::kHelp;
            return o;
        }
        if(argument.size() < 2 || argument[0] != '-') {
            words.push_back(argument);
            continue;
        }
        const size_t equals = argument.starts_with("--") ? argument.find('=') : argument.npos;
        const std::string name = argument.substr(0, equals);
        const OptionInfo& option = optionNamed(name);
        std::string value;
        if(!option.hasValue) {
            if(equals != argument.npos)
                throw Error(name + " takes no value: it is on if it is there, and off if it isn't");
        } else if(equals != argument.npos) {
            value = argument.substr(equals + 1);
        } else if(i + 1 < arguments.size() && !arguments[i + 1].starts_with("--")) {
            value = arguments[++i];
        }
        if(option.hasValue && value.empty())
            throw Error(name + " needs a value");
        try {
            option.set(o, value);
        }
        catch(const Error& e) {
            throw Error(name + ": " + e.what());
        }
        given.push_back(&option);
    }

    if(words.empty())
        return o;
    if(words[0] == "help" || words[0] == "version") {
        o.command = words[0] == "help" ? Command::kHelp : Command::kVersion;
        return o;
    }
    for(const CommandInfo& command : COMMANDS)
        if(words[0] == command.name) {
            o.command = command.command;
            o.args.assign(words.begin() + 1, words.end());
            checkCombination(o, command, given);
            return o;
        }
    o.args = words;
    return o;
}
