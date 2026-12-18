#pragma once
// Navigation for AI characters (docs/ai.md). A tiled Recast navmesh is built on worker threads around the focus
// (the active camera) from the static collision geometry in physics, and rebuilt where that geometry changes.
// DetourCrowd plans paths and steers agents around each other and the player; the steering becomes the move
// input of each agent's character controller. Off the navmesh, agents walk straight to their goal.
// Recast/Detour headers are included only in nav.cpp.
#include "core/math.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kairn {

class World;
class Physics;
class Assets;

namespace nav {

struct Stats {
    uint32_t agents = 0, moving = 0, stuck = 0;
    uint32_t tiles = 0, building = 0, polys = 0;
    float buildMs = 0; // average worker time per tile
    float ms = 0;      // main-thread time per frame (crowd steering and agents), smoothed
};

// Starts walking `entity` to `goal` at `speed` m/s. Returns "" or an error (no character, ...).
std::string moveTo(World& world, uint64_t entity, float3 goal, float speed);
void stop(World& world, uint64_t entity);
// A random reachable point on the navmesh within about `radius` of `center`. `roads` false keeps it off road
// surfaces. Without a navmesh there: a random point on the ground.
float3 randomPoint(World& world, float3 center, float radius, bool roads = false);
// The nearest navmesh point within `reach` meters, or nothing.
bool nearestPoint(float3 p, float reach, float3& out);
// Is there a navmesh path from a to b? (corners in `path` if given)
bool findPath(float3 a, float3 b, std::vector<float3>* path = nullptr);

// Draw the navmesh as an overlay entity ("navmesh_debug"): green walkways, orange roads.
void setDebug(bool on);
bool debug();

// Streams navmesh tiles around `focus`, applies finished builds, plans and steers every agent. Main thread,
// before physics.
void update(World& world, Physics& physics, Assets& assets, float3 focus, float dt);
const Stats& stats();
void shutdown(); // waits for tile builds, frees the navmesh

} // namespace nav
} // namespace kairn
