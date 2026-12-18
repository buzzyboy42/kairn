#pragma once
// What NPCs can hear: noises (gunshots, screams, explosions...) made at a place, heard within a radius, remembered
// for a while. The combat module makes gunshot and death noises; scripts add their own with ai.noise. Brains ask
// with npc:heard(). Platform-free.
#include "core/math.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kairn::senses {

struct Noise {
    float3 pos;
    float radius = 30;
    std::string kind;   // "gunshot", "death", ... (free text)
    uint64_t by = 0;    // who made it (0 = nobody in particular)
    double time = 0;    // senses clock when made
};

void noise(float3 pos, float radius, const std::string& kind, uint64_t by);
// Noises within earshot of `at` (inside their radius), newest first, no older than maxAge seconds.
std::vector<Noise> heard(float3 at, float maxAge);
double now();
void advance(float dt);
void clear();
size_t count();

} // namespace kairn::senses
