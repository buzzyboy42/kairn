#pragma once
// Lets other threads (the MCP server) run work on the main thread and wait for
// the result with a timeout. The engine drains the queue once per frame.
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace kairn {

class MainQueue {
public:
    void post(std::function<void()> fn) {
        std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(fn));
    }

    // Run fn on the main thread and wait up to `timeout`. Returns nullopt on timeout.
    template <class T>
    std::optional<T> call(std::function<T()> fn, std::chrono::milliseconds timeout) {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        post([promise, fn = std::move(fn)] { promise->set_value(fn()); });
        if (future.wait_for(timeout) != std::future_status::ready) return std::nullopt;
        return future.get();
    }

    void drain() {
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard lock(mutex_);
            tasks.swap(tasks_);
        }
        for (auto& t : tasks) t();
    }

private:
    std::mutex mutex_;
    std::vector<std::function<void()>> tasks_;
};

} // namespace kairn
