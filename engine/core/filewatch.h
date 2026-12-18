#pragma once
// Polling file watcher. A background thread scans watched directories and records
// changed files; the main thread drains them with poll(). Swap to FSEvents /
// ReadDirectoryChangesW later without changing this interface.
#include <filesystem>
#include <string>
#include <vector>

namespace kairn {

class FileWatcher {
public:
    FileWatcher();
    ~FileWatcher();
    // Watch a directory recursively for files with one of the given extensions (e.g. ".luau").
    void watch(const std::filesystem::path& dir, std::vector<std::string> extensions);
    void start(int intervalMs = 250);
    void stop();
    std::vector<std::filesystem::path> poll(); // changed/added files since last poll

private:
    struct Impl;
    Impl* impl_;
};

} // namespace kairn
