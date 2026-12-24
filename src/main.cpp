// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include <climits>
#include <cstdio>
#include <cstring>

#include "cancel.h"
#include "commands.h"
#include "options.h"
#include "plan.h"
#include "util.h"

static const char* USAGE =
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
    "Transfer:\n"
    "  --transport T      rdma (default) or tcp. verbs3 never switches to TCP by itself.\n"
    "  --threads N        worker threads (default %d)\n"
    "  --concurrency N    requests in flight per thread (default: 8 to 32, more for smaller parts)\n"
    "  --part-size SIZE   part size for uploads, range size for downloads (default %s)\n"
    "  --skip-unchanged   sync: skip files whose remote copy has the same size and is newer\n"
    "  --compare          bench: run RDMA and then TCP\n"
    "  --duration SEC     bench: length of each phase (default %.0f)\n"
    "RDMA:\n"
    "  --nics LIST        spread the work over these NICs, such as mlx5_0,mlx5_1 (default: the NIC\n"
    "                     that the route to the server uses)\n"
    "  --traffic-class N  RoCE traffic class, 0 to 255 (if the system doesn't set one)\n"
    "  --dc-key KEY       must match the server's (default 0x%x)\n"
    "Output:\n"
    "  -v, -vv            explain the RDMA side; -vv adds full headers\n";

static Options parseArgs(int argc, char** argv)
{
    Options o;
    bool small = false;
    auto number = [](const std::string& s, long min, long max) {
        char* end;
        const long v = strtol(s.c_str(), &end, 10);
        if(s.empty() || *end || v < min || v > max)
            throw Error(strf("'%s' is not a number from %ld to %ld", s.c_str(), min, max));
        return int(v);
    };
    auto key = [](const std::string& s) {
        size_t used = 0;
        unsigned long v = ULONG_MAX;
        try {
            v = std::stoul(s, &used, 0);
        }
        catch(const std::exception&) {
        }
        if(used != s.size() || v > UINT32_MAX)
            throw Error("'" + s + "' is not a 32-bit key such as 0xffeeddcc");
        return uint32_t(v);
    };
    for(int i = 1; i < argc; i++) {
        std::string a = argv[i], inlineValue;
        bool hasInline = false;
        if(a.starts_with("--"))
            if(const size_t eq = a.find('='); eq != a.npos)
                inlineValue = a.substr(eq + 1), a = a.substr(0, eq), hasInline = true;
        auto value = [&]() -> std::string {
            if(hasInline)
                return inlineValue;
            if(i + 1 >= argc)
                throw Error(a + " needs a value");
            return argv[++i];
        };
        if(a == "--endpoint")
            o.endpoint = value();
        else if(a == "--profile")
            o.profile = value();
        else if(a == "--region")
            o.region = value();
        else if(a == "--threads")
            o.threads = number(value(), 1, 1024);
        else if(a == "--concurrency")
            o.concurrency = number(value(), 1, 1024);
        else if(a == "--duration")
            o.duration = number(value(), 1, 86400);
        else if(a == "--part-size") {
            o.partSize = parseSize(value());
            small = o.partSize < 5 * 1024 * 1024;
        }
        else if(a == "--transport") {
            const std::string t = value();
            if(t != "rdma" && t != "tcp")
                throw Error("--transport must be rdma or tcp");
            o.rdma = t == "rdma";
        }
        else if(a == "--nics")
            o.nics = value();
        else if(a == "--traffic-class")
            o.rdmaSettings.trafficClass = number(value(), 0, 255);
        else if(a == "--dc-key")
            o.rdmaSettings.dcKey = key(value());
        else if(a == "--version")
            o.command = "version";
        else if(a == "--skip-unchanged")
            o.skipUnchanged = true;
        else if(a == "--compare")
            o.compare = true;
        else if(a == "--insecure")
            o.insecure = true;
        else if(a == "-v")
            o.verbose = std::max(o.verbose, 1);
        else if(a == "-vv")
            o.verbose = 2;
        else if(a == "-h" || a == "--help")
            o.command = "help";
        else if(a.size() > 1 && a[0] == '-')
            throw Error("unknown option " + a);
        else if(o.command.empty())
            o.command = a;
        else
            o.args.push_back(a);
    }
    if(small && o.command != "bench")
        throw Error("S3 needs parts of at least 5 MiB");
    return o;
}

int main(int argc, char** argv)
{
    installSignalHandlers();
    try {
        const Options o = parseArgs(argc, argv);
        if(o.command == "check")
            return runCheck(o);
        if(o.command == "cp")
            return runCp(o);
        if(o.command == "sync")
            return runSync(o);
        if(o.command == "bench")
            return runBench(o);
        if(o.command == "version") {
            printf("verbs3 %s\n", VERBS3_VERSION);
            return 0;
        }
        const Options d;
        fprintf(o.command == "help" ? stdout : stderr, USAGE, DEFAULT_THREADS, humanBytes(d.partSize).c_str(),
            d.duration, DEFAULT_DC_KEY);
        return o.command == "help" ? 0 : 2;
    }
    catch(const std::exception& e) {
        fflush(stdout);
        fprintf(stderr, "verbs3: %s\n", e.what());
        return interrupted ? 130 : 1;
    }
}
