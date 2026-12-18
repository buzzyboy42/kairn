#pragma once
// Engine log: thread-safe ring buffer, mirrored to stdout.
// Every entry has a monotonically increasing sequence number so tools can ask
// for "what's new since N" instead of re-reading everything.
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace kairn::log {

enum class Level : uint8_t { Trace, Info, Warn, Error };

struct Entry {
    uint64_t seq;
    Level level;
    double time;        // seconds since engine start
    std::string system; // "render", "script", "mcp", ...
    std::string msg;
    std::string where;  // "file:line" of the *user-facing* source when known (script, shader), else empty
};

void write(Level level, std::string_view system, std::string msg, std::string where = {});

struct Filter {
    Level minLevel = Level::Info;
    uint64_t sinceSeq = 0;   // only entries with seq > sinceSeq
    std::string contains;    // case-insensitive substring over system+msg+where
    size_t limit = 50;       // newest N matching entries
};
std::vector<Entry> query(const Filter& f);
uint64_t lastSeq();
double now();
const char* levelTag(Level l); // "T","I","W","E"
Level parseLevel(std::string_view s, Level fallback);

template <class... A> void info(std::string_view sys, std::format_string<A...> f, A&&... a) {
    write(Level::Info, sys, std::format(f, std::forward<A>(a)...));
}
template <class... A> void warn(std::string_view sys, std::format_string<A...> f, A&&... a) {
    write(Level::Warn, sys, std::format(f, std::forward<A>(a)...));
}
template <class... A> void error(std::string_view sys, std::format_string<A...> f, A&&... a) {
    write(Level::Error, sys, std::format(f, std::forward<A>(a)...));
}

} // namespace kairn::log
