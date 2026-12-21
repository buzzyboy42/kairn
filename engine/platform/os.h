#pragma once
// Kairn OS layer: the few operating-system calls engine code needs that the C++ library and SDL don't cover.
// Everything here has a POSIX (macOS) and a Windows version in os.cpp; engine code calls these instead.
#include <cstdint>
#include <ctime>
#include <string>

namespace kairn::os {

int processId();
// Run a command line through the system shell (sh on macOS, cmd.exe on Windows), appending everything it prints to
// `output` (add 2>&1 to the command to include stderr). Returns its exit status: 0 = success, -1 = could not start.
int run(const std::string& command, std::string& output);
// Make a listening socket refuse a port another process already listens on, yet still allow a quick restart:
// SO_REUSEADDR on macOS; SO_EXCLUSIVEADDRUSE on Windows, where SO_REUSEADDR would let it steal the port instead.
void exclusiveBind(uintptr_t socket);
// `t` broken down as UTC.
std::tm utc(std::time_t t);
// File name suffix of executables: "" on macOS, ".exe" on Windows.
inline constexpr const char* kExeSuffix =
#ifdef _WIN32
    ".exe";
#else
    "";
#endif

} // namespace kairn::os
