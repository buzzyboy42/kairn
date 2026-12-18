#pragma once
// Minimal job system: a fixed worker pool with fire-and-forget jobs and parallel_for.
// Will grow into a fiber/priority scheduler once streaming and animation need it.
#include <cstddef>
#include <functional>

namespace kairn::jobs {

void init(unsigned workerCount = 0); // 0 = hardware threads - 1
void shutdown();
unsigned workerCount();

void submit(std::function<void()> job);

// Runs fn(i) for i in [0, count), split across workers; blocks until all are done.
// The calling thread participates.
void parallelFor(size_t count, const std::function<void(size_t)>& fn, size_t minBatch = 64);

} // namespace kairn::jobs
