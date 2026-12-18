#pragma once
// Water (the `water` prop): wave simulation and surface queries. Platform-free.
//
// Waves are Tessendorf FFT waves: a JONSWAP wind-sea spectrum (wind speed, direction, fetch) on three cascades of
// different tile sizes, evolved and inverse-transformed on the CPU every frame (job system). The CPU keeps the
// result, so physics (buoyancy, wading) sees exactly the surface the renderer draws; the renderer uploads one 3D
// texture per body (render/water.cpp, shaders/water.slang).
#include "core/math.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace kairn {
class World;
}

namespace kairn::water {

constexpr int kN = 64;          // texels per cascade side
constexpr int kCascades = 3;
constexpr int kMaxBodies = 4;   // simulated and drawn at once: the nearest to the camera

// A body of water near the camera, as simulated this frame.
struct Body {
    uint64_t entity = 0;
    float level = 0;            // rest height (world y)
    float2 center, half;        // xz extent; an ocean has a huge one
    bool ocean = false;
    float wind = 0, choppy = 1, clarity = 8;
    float3 color;
    float lengths[kCascades] = {};  // tile size per cascade, m
    float amplitude = 0;            // highest crest this frame, m above level
    // kN x kN x (2 * kCascades) RGBA16F texels (3D texture slices): per cascade, displacement (dx, height, dz,
    // jacobian) then slope (dh/dx, dh/dz, 0, 0).
    const std::vector<uint16_t>* gpu = nullptr;
    uint32_t serial = 0;            // changes when `gpu` does
    uint32_t revision = 0;          // the prop's revision (renderer: recreate what it keeps)
};

struct Sample {
    float height = 0;           // surface y
    float3 normal{0, 1, 0};
    float clarity = 8;
    uint64_t body = 0;
};

struct Stats {
    uint32_t bodies = 0, simulated = 0;
    float ms = 0;               // CPU time of the last update (all cascades, all bodies)
};

// Once per game step, before physics: find the water bodies, simulate the nearest at game time `time`.
void update(World& world, float3 focus, double time);
// The water surface over (x, z), if any water covers it (the simulated bodies; others as flat at their level).
std::optional<Sample> surface(float x, float z);
const std::vector<Body>& bodies(); // nearest first

// Every water body's rest extent (navmesh: no walking where it is deep). `revision` changes when any extent does.
struct Extent {
    float2 center, half;
    float level = 0;
};
std::vector<Extent> extents();
uint64_t extentsRevision();
const Stats& stats();
void shutdown();

} // namespace kairn::water
