// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#include "util.h"

#include <charconv>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <random>
#include <sys/resource.h>
#include <system_error>
#include <unistd.h>

void throwSystemError(int error, const std::string& what)
{
    throw Error(what + ": " + std::generic_category().message(error));
}

std::string strf(const char* fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    const int n = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    std::string s(n > 0 ? n : 0, '\0');
    vsnprintf(s.data(), s.size() + 1, fmt, ap2);
    va_end(ap2);
    return s;
}

std::string humanBytes(uint64_t n)
{
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double v = double(n);
    int u = 0;
    while(v >= 1024 && u < 5)
        v /= 1024, u++;
    return u ? strf("%.1f %s", v, units[u]) : strf("%llu B", (unsigned long long)n);
}

uint64_t parseSize(const std::string& s)
{
    char* end = nullptr;
    const double v = strtod(s.c_str(), &end);
    std::string unit = toLower(end);
    for(const char* suffix : {"ib", "b"})
        if(unit.size() > strlen(suffix) && unit.ends_with(suffix))
            unit.resize(unit.size() - strlen(suffix));
    const size_t shift = unit.empty() || unit == "b" ? 0 : std::string("kmgt").find(unit) * 10 + 10;
    if(end == s.c_str() || v <= 0 || unit.size() > 1 || shift > 40)
        throw Error("not a size: " + s);
    return uint64_t(v * double(1ull << shift));
}

std::optional<uint64_t> parseByteCount(std::string_view s)
{
    uint64_t n = 0;
    const char* const end = s.data() + s.size();
    const auto [stop, error] = std::from_chars(s.data(), end, n); // takes no sign and no spaces
    if(error != std::errc() || stop != end)
        return {};
    return n;
}

std::string toLower(std::string s)
{
    for(char& c : s)
        c = char(tolower((unsigned char)c));
    return s;
}

std::string trim(const std::string& s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    return b == s.npos ? "" : s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

std::string readLine(const std::string& path)
{
    std::ifstream f(path);
    std::string line;
    std::getline(f, line);
    return trim(line);
}

uint64_t availableMemory()
{
    std::ifstream f("/proc/meminfo");
    std::string name;
    uint64_t kb = 0;
    while(f >> name >> kb && name != "MemAvailable:")
        f.ignore(100, '\n');
    return kb * 1024;
}

uint64_t lockableMemory()
{
    rlimit rl{};
    getrlimit(RLIMIT_MEMLOCK, &rl);
    return geteuid() == 0 || rl.rlim_cur == RLIM_INFINITY ? UINT64_MAX : rl.rlim_cur;
}

void fillRandom(void* buf, size_t len)
{
    std::random_device rd;
    std::mt19937_64 rng((uint64_t(rd()) << 32) | rd());
    auto* p = static_cast<unsigned char*>(buf);
    for(size_t i = 0; i < len; i += 8) {
        const uint64_t v = rng();
        memcpy(p + i, &v, std::min<size_t>(8, len - i));
    }
}
