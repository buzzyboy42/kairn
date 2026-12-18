#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>

namespace kairn::log {
namespace {
constexpr size_t kCapacity = 4000;
std::mutex g_mutex;
std::deque<Entry> g_entries;
uint64_t g_seq = 0;
const auto g_start = std::chrono::steady_clock::now();

std::string lower(std::string_view s) {
    std::string r(s);
    std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return r;
}
} // namespace

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
}

const char* levelTag(Level l) {
    switch (l) {
    case Level::Trace: return "T";
    case Level::Info: return "I";
    case Level::Warn: return "W";
    case Level::Error: return "E";
    }
    return "?";
}

Level parseLevel(std::string_view s, Level fallback) {
    std::string l = lower(s);
    if (l == "trace" || l == "t") return Level::Trace;
    if (l == "info" || l == "i") return Level::Info;
    if (l == "warn" || l == "warning" || l == "w") return Level::Warn;
    if (l == "error" || l == "e") return Level::Error;
    return fallback;
}

void write(Level level, std::string_view system, std::string msg, std::string where) {
    double t = now();
    {
        std::lock_guard lock(g_mutex);
        g_entries.push_back(Entry{++g_seq, level, t, std::string(system), msg, where});
        if (g_entries.size() > kCapacity) g_entries.pop_front();
    }
    const char* color = level == Level::Error ? "\x1b[31m" : level == Level::Warn ? "\x1b[33m" : "\x1b[0m";
    std::fprintf(stdout, "%s[%7.2f %s %s] %s%s%s\x1b[0m\n", color, t, levelTag(level), std::string(system).c_str(),
                 msg.c_str(), where.empty() ? "" : "  @ ", where.c_str());
    std::fflush(stdout);
}

std::vector<Entry> query(const Filter& f) {
    std::string needle = lower(f.contains);
    std::vector<Entry> out;
    std::lock_guard lock(g_mutex);
    for (auto it = g_entries.rbegin(); it != g_entries.rend() && out.size() < f.limit; ++it) {
        if (it->seq <= f.sinceSeq) break;
        if (it->level < f.minLevel) continue;
        if (!needle.empty() && lower(it->system + " " + it->msg + " " + it->where).find(needle) == std::string::npos)
            continue;
        out.push_back(*it);
    }
    std::reverse(out.begin(), out.end());
    return out;
}

uint64_t lastSeq() {
    std::lock_guard lock(g_mutex);
    return g_seq;
}

} // namespace kairn::log
