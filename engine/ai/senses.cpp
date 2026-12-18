// NPC hearing (see senses.h).
#include "ai/senses.h"

#include <deque>

namespace kairn::senses {

namespace {
constexpr size_t kMax = 256;     // newest kept
constexpr double kForget = 60.0; // s
std::deque<Noise> g_noises;      // oldest first
double g_time = 0;
} // namespace

void noise(float3 pos, float radius, const std::string& kind, uint64_t by) {
    g_noises.push_back({pos, radius, kind, by, g_time});
    while (g_noises.size() > kMax) g_noises.pop_front();
}

std::vector<Noise> heard(float3 at, float maxAge) {
    std::vector<Noise> out;
    for (auto it = g_noises.rbegin(); it != g_noises.rend(); ++it) {
        if (g_time - it->time > maxAge) break;
        if (length(it->pos - at) <= it->radius) out.push_back(*it);
    }
    return out;
}

double now() { return g_time; }

void advance(float dt) {
    g_time += dt;
    while (!g_noises.empty() && g_time - g_noises.front().time > kForget) g_noises.pop_front();
}

void clear() { g_noises.clear(); }

size_t count() { return g_noises.size(); }

} // namespace kairn::senses
