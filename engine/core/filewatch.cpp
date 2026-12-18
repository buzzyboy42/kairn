#include "core/filewatch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

namespace fs = std::filesystem;

namespace kairn {

struct FileWatcher::Impl {
    struct Watch {
        fs::path dir;
        std::vector<std::string> exts;
    };
    std::vector<Watch> watches;
    std::unordered_map<std::string, fs::file_time_type> mtimes;
    std::set<fs::path> changed;
    std::mutex mutex;
    std::condition_variable cv;
    std::thread thread;
    std::atomic<bool> running{false};
    bool primed = false;

    void scan() {
        std::vector<Watch> ws;
        {
            std::lock_guard lock(mutex);
            ws = watches;
        }
        std::vector<fs::path> found;
        for (auto& w : ws) {
            std::error_code ec;
            if (!fs::exists(w.dir, ec)) continue;
            for (auto it = fs::recursive_directory_iterator(w.dir, ec); !ec && it != fs::recursive_directory_iterator();
                 it.increment(ec)) {
                if (!it->is_regular_file(ec)) continue;
                auto ext = it->path().extension().string();
                if (std::find(w.exts.begin(), w.exts.end(), ext) == w.exts.end()) continue;
                auto t = it->last_write_time(ec);
                if (ec) continue;
                auto key = it->path().string();
                auto m = mtimes.find(key);
                if (m == mtimes.end()) {
                    mtimes[key] = t;
                    if (primed) found.push_back(it->path());
                } else if (m->second != t) {
                    m->second = t;
                    found.push_back(it->path());
                }
            }
        }
        primed = true;
        if (!found.empty()) {
            std::lock_guard lock(mutex);
            changed.insert(found.begin(), found.end());
        }
    }
};

FileWatcher::FileWatcher() : impl_(new Impl) {}
FileWatcher::~FileWatcher() {
    stop();
    delete impl_;
}

void FileWatcher::watch(const fs::path& dir, std::vector<std::string> extensions) {
    std::lock_guard lock(impl_->mutex);
    impl_->watches.push_back({dir, std::move(extensions)});
}

void FileWatcher::start(int intervalMs) {
    impl_->scan(); // prime mtimes so existing files don't report as changes
    impl_->running = true;
    impl_->thread = std::thread([this, intervalMs] {
        while (impl_->running) {
            {
                std::unique_lock lock(impl_->mutex);
                impl_->cv.wait_for(lock, std::chrono::milliseconds(intervalMs), [this] { return !impl_->running; });
            }
            if (!impl_->running) break;
            impl_->scan();
        }
    });
}

void FileWatcher::stop() {
    if (!impl_->running) return;
    impl_->running = false;
    impl_->cv.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

std::vector<fs::path> FileWatcher::poll() {
    std::lock_guard lock(impl_->mutex);
    std::vector<fs::path> out(impl_->changed.begin(), impl_->changed.end());
    impl_->changed.clear();
    return out;
}

} // namespace kairn
