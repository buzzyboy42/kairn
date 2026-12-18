#pragma once
// Ragdolls (docs/ragdoll.md): an animated character goes limp and physics poses its skeleton.
//
// The body plan comes from the skeleton and the mesh: joints that carry enough of the mesh get a capsule fitted to
// their vertices; knees and elbows get hinges, the rest swing-twist joints with limits by what the joint is (spine,
// neck, shoulder, ...). Plans are built once per model and scale. While ragdolled the character controller is out of
// physics, the entity follows the pelvis, and the skin matrices come from the bodies. Getting up blends from the
// lying pose back into the character's animation.
//
// Triggers: being struck by a car or another moving body (ragdoll prop `impact`), falling fast (`fall`), scripts.
#include "core/math.h"

#include <flecs.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace kairn {
class World;
class Physics;
class Assets;
struct PhysicsEvent;
} // namespace kairn

namespace kairn::ragdoll {

struct StartOptions {
    std::string cause = "script";
    float3 velocity;      // added to every part (on top of how the character was moving)
    float3 impulse;       // N·s, at `part` (empty: spread over the whole body)
    std::string part;
    uint64_t by = 0;      // what struck it (for the event)
    float speed = 0;
    float3 struck;        // the striker's velocity: low parts are swept along faster than high ones (they fold
                          // over the bonnet and get thrown ahead instead of slipping under the bumper)
    bool stagger = false; // a knock: legs brace and the trunk is pulled upright for a moment; it may stay up
    bool dead = false;    // never gets up by itself; the muscles let go within a moment
};

std::string start(World& world, Physics& physics, flecs::entity e, const StartOptions& opts);
// Gets up: with the model's "getup_back" / "getup_front" clip when it lies on its back / front and getUpClip is
// set, else by blending from the lying pose into its animation over `blend` seconds.
std::string stop(World& world, Physics& physics, flecs::entity e, float blend, bool getUpClip = true);
std::string impulse(Physics& physics, flecs::entity e, const std::string& part, float3 impulse);
nlohmann::json state(World& world, flecs::entity e);

void onPhysicsEvent(World& world, Physics& physics, const PhysicsEvent& ev); // strikes knock characters over
// After animation::update: falls, poses ragdolled skeletons, moves their entities, gets them up.
void update(World& world, Physics& physics, float dt);
void clear(World& world); // physics was cleared (a reset): nobody is a ragdoll any more

// Started / got up since the last call, for the engine's events and the on_ragdoll script hook.
struct Event {
    std::string entity;
    std::string event; // "start" | "stagger" | "recover" (stayed on its feet) | "get_up"
    std::string cause, by;
    float speed = 0;
};
std::vector<Event> takeEvents();

// Which bone a ray hits on an animated character (its ragdoll body plan's capsules, posed like the animation or, if
// limp, its bodies). nullopt: the ray passes between the bones.
struct BoneHit {
    std::string joint;
    int part = -1;
    float dist = 0;
    float3 pos;
};
std::optional<BoneHit> hitTest(World& world, Physics& physics, flecs::entity e, float3 origin, float3 dir, float maxDist);
// The joint a ragdoll's body part belongs to ("" if unknown).
std::string partJoint(flecs::entity e, int part);
// Mark a ragdoll as dead (no get-up, muscles let go), e.g. killed while already limp.
void kill(flecs::entity e);

struct Stats {
    uint32_t active = 0, rising = 0, bodies = 0, plans = 0;
    float ms = 0;
};
const Stats& stats();

} // namespace kairn::ragdoll
