// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "bench_report.h"

#include <algorithm>

#include "util.h"

namespace {

using Value = std::optional<double>;

Value bytesPerSecond(const PhaseResult& r)
{
    return r.counts.requests ? Value(double(r.counts.bytes) / r.seconds) : std::nullopt;
}

Value requestsPerSecond(const PhaseResult& r)
{
    return r.counts.requests ? Value(double(r.counts.requests) / r.seconds) : std::nullopt;
}

Value milliseconds(const Value& seconds)
{
    return seconds ? Value(*seconds * 1000) : std::nullopt;
}

double machine(const CpuCores& c)
{
    return c.user + c.kernel + c.interrupts;
}

// A row with one value of the CPU use
auto cores(double (*get)(const CpuCores&))
{
    return [get](const PhaseResult& r) { return r.cpu ? Value(get(*r.cpu)) : std::nullopt; };
}

Value coresPer10GB(const PhaseResult& r)
{
    const Value rate = bytesPerSecond(r);
    return r.cpu && rate ? Value(machine(*r.cpu) / (*rate / 1e10)) : std::nullopt;
}

} // namespace

std::string resultTable(const std::vector<PhaseResult>& results)
{
    std::string table = strFormat("\n%-26s", "");
    for(const PhaseResult& r : results)
        table += strFormat("%12s", r.name.c_str());
    table += "\n";
    const auto row = [&](const char* label, int digits, auto get) {
        table += strFormat("%-26s", label);
        for(const PhaseResult& r : results) {
            const Value value = get(r);
            table += value ? strFormat("%12.*f", digits, *value) : strFormat("%12s", "n/a");
        }
        table += "\n";
    };
    const auto scaled = [](Value value, double unit) { return value ? Value(*value / unit) : std::nullopt; };
    row("Throughput (GB/s)", 2, [&](const PhaseResult& r) { return scaled(bytesPerSecond(r), 1e9); });
    row("Throughput (Gb/s)", 1, [&](const PhaseResult& r) { return scaled(bytesPerSecond(r), 1e9 / 8); });
    row("Requests per second", 0, requestsPerSecond);
    row("Latency p50 (ms)", 2, [](const PhaseResult& r) { return milliseconds(r.counts.latencies.percentile(0.5)); });
    row("Latency p99 (ms)", 2, [](const PhaseResult& r) { return milliseconds(r.counts.latencies.percentile(0.99)); });
    row("CPU cores, whole machine", 2, cores(machine));
    row("  user", 2, cores([](const CpuCores& c) { return c.user; }));
    row("  kernel", 2, cores([](const CpuCores& c) { return c.kernel; }));
    row("  interrupts", 2, cores([](const CpuCores& c) { return c.interrupts; }));
    row("CPU cores per 10 GB/s", 2, coresPer10GB);
    row("CPU cores, verbs3 only", 2, cores([](const CpuCores& c) { return c.process; }));
    row("Different objects", 0, [](const PhaseResult& r) { return Value(double(r.counts.objects)); });
    row("Retries", 0, [](const PhaseResult& r) { return Value(double(r.retries)); });

    if(std::any_of(results.begin(), results.end(), [](const PhaseResult& r) { return r.retries > 0; }))
        table += "\nThe latency is that of the last attempt of a request. Earlier attempts and the pauses after them are "
            "not in it.\n";
    for(const PhaseResult& r : results)
        if(r.counts.requests == 0)
            table += "\nNo request of " + r.name + " ended in the measured time. Use a longer --duration or a smaller "
                "--part-size.\n";
    return table;
}
