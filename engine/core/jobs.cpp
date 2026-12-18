#include "core/jobs.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace kairn::jobs {
namespace {
std::vector<std::thread> g_workers;
std::deque<std::function<void()>> g_queue;
std::mutex g_mutex;
std::condition_variable g_cv;
bool g_quit = false;

bool tryRunOne() {
    std::function<void()> job;
    {
        std::lock_guard lock(g_mutex);
        if (g_queue.empty()) return false;
        job = std::move(g_queue.front());
        g_queue.pop_front();
    }
    job();
    return true;
}

void workerMain() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return g_quit || !g_queue.empty(); });
            if (g_quit && g_queue.empty()) return;
            job = std::move(g_queue.front());
            g_queue.pop_front();
        }
        job();
    }
}
} // namespace

void init(unsigned n) {
    if (n == 0) n = std::max(1u, std::thread::hardware_concurrency() - 1);
    g_quit = false;
    for (unsigned i = 0; i < n; ++i) g_workers.emplace_back(workerMain);
}

void shutdown() {
    {
        std::lock_guard lock(g_mutex);
        g_quit = true;
    }
    g_cv.notify_all();
    for (auto& t : g_workers) t.join();
    g_workers.clear();
}

unsigned workerCount() { return (unsigned)g_workers.size(); }

void submit(std::function<void()> job) {
    {
        std::lock_guard lock(g_mutex);
        g_queue.push_back(std::move(job));
    }
    g_cv.notify_one();
}

void parallelFor(size_t count, const std::function<void(size_t)>& fn, size_t minBatch) {
    if (count == 0) return;
    size_t batches = std::min<size_t>((count + minBatch - 1) / minBatch, workerCount() + 1);
    if (batches <= 1) {
        for (size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    size_t per = (count + batches - 1) / batches;
    std::atomic<size_t> remaining{batches};
    auto runBatch = [&](size_t b) {
        size_t begin = b * per, end = std::min(count, begin + per);
        for (size_t i = begin; i < end; ++i) fn(i);
        remaining.fetch_sub(1, std::memory_order_acq_rel);
    };
    for (size_t b = 1; b < batches; ++b) submit([&, b] { runBatch(b); });
    runBatch(0);
    // Help drain the queue instead of spinning idle.
    while (remaining.load(std::memory_order_acquire) != 0) {
        if (!tryRunOne()) std::this_thread::yield();
    }
}

} // namespace kairn::jobs
