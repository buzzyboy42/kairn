#include "platform/os.h"

#include <cstdio>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace kairn::os {

int processId() {
#ifdef _WIN32
    return _getpid();
#else
    return (int)::getpid();
#endif
}

int run(const std::string& command, std::string& output) {
#ifdef _WIN32
    // cmd.exe /c strips the first and last quote of the line, so a command that starts with a quoted path (the usual
    // case) needs one more pair around the whole thing.
    FILE* p = _popen(("\"" + command + "\"").c_str(), "r");
#else
    FILE* p = popen(command.c_str(), "r");
#endif
    if (!p) return -1;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) output += buf;
#ifdef _WIN32
    return _pclose(p);
#else
    return pclose(p);
#endif
}

std::tm utc(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return tm;
}

} // namespace kairn::os
