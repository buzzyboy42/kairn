#pragma once
// Physics: Jolt rigid bodies and character controllers, kept in sync with the ECS.
// Entities with a `Body` get a rigid body; entities with a `Character` get a capsule controller.
// Static/kinematic bodies follow their Transform; dynamic bodies and characters write their Transform back.
// Setting the Transform of a dynamic body or character from outside teleports it (velocity reset).
// The simulation runs at a fixed 60 Hz (up to 4 steps per frame).
#include "core/math.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kairn {

class Assets;
class World;

struct RayHit {
    uint64_t entity = 0; // 0 = a body without an entity
    float3 pos, normal;
    float dist = 0;
    int part = -1;       // a ragdoll's body part (index into its plan), else -1
};

// What a character should do. Set every frame (player) or whenever it changes (scripts); jump is one-shot.
struct CharacterControl {
    float2 move;               // world-space direction on the ground (x, z), length 0-1
    bool jump = false;
    bool sprint = false;
    bool toggleCrouch = false; // edge, latched until a fixed step consumes it
    std::optional<float> yaw;  // face this way (degrees); otherwise the character turns toward its movement
};

// What a vehicle's driver does. Set every frame by whoever drives it (the player, the traffic AI, a script).
struct VehicleControl {
    float throttle = 0; // -1..1: forward / reverse (the gearbox picks the gear)
    float steer = 0;    // -1..1: left / right
    float brake = 0;    // 0..1
    bool handbrake = false;
};

struct VehicleState {
    bool exists = false;
    float speed = 0;          // m/s along the car's forward axis (negative backing up)
    float rpm = 0;
    float steering = 0; // normalized driver input for the cabin wheel
    float throttle = 0;       // what the engine is given, -1..1 (0 once flooded)
    int gear = 0;             // 0 neutral, -1 reverse
    float3 velocity;
    std::vector<int> wheelJoints;    // per wheel: the model joint it poses (-1 = none)
    std::vector<float3> wheelHubs;   // per wheel: rest hub position, model space
    std::vector<float4x4> wheels;    // per wheel: wheel space (axle along X, hub at origin) -> model space, now
    float flooded = 0;        // 0-1: how much water is inside (it floats, then sinks; the engine dies past 0.3)
};

struct CharacterState {
    bool exists = false, grounded = false;
    bool swimming = false;    // floating in deep water (no ground under the feet that matters)
    float water = 0;          // how deep the feet are under the water surface (m; 0 = dry)
    float3 velocity;
    bool crouched = false; // actual stance, including when a low ceiling prevents standing
};

struct PhysicsEvent {
    enum Kind { Contact, Jump, Land, Struck } kind;
    uint64_t a = 0, b = 0; // entities (b only for contacts and strikes)
    float speed = 0;       // contact: closing speed; land: fall speed; struck: how fast b came at character a (m/s)
    float3 pos;            // contact / struck: where they touched
    float3 velocity;       // struck: b's velocity
};

// A ragdoll's body plan: bodies on a skeleton's joints, joined by limited joints. engine/anim/ragdoll.cpp builds it
// from the skeleton and mesh; physics turns it into Jolt bodies. Everything is in the plan's model space at rest
// (the entity's scale applied, no rotation or position).
struct BodyPose {
    float3 pos;
    quat rot;
};
struct RagdollPart {
    std::string joint;
    int parent = -1;             // part index; parents come first; -1 = the root part
    BodyPose rest;               // body frame at rest; its origin is the joint
    float3 a, b;                 // capsule segment in the body frame
    float radius = 0.05f, mass = 1;
    bool torso = false;          // pelvis, spine, chest: floats a little higher in water (lungs)
    bool hinge = false;          // a knee or elbow; else a swing-twist joint (ball with a twist limit)
    float3 axis;                 // hinge: the bend axis; swing-twist: the twist axis (along the bone)
    float3 normal;               // perpendicular to axis
    float bendMin = 0, bendMax = 0;                 // hinge limits (radians)
    float swing = 0.5f, twistMin = -0.3f, twistMax = 0.3f; // swing-twist limits (radians)
};
struct RagdollPlan {
    std::vector<RagdollPart> parts;
};

// Body user data / RayHit::entity / event ids for the terrain (it is not an entity).
constexpr uint64_t kTerrainBodyId = 0xFFFFFFFFFFFF0001ull;

struct PhysicsStats {
    uint32_t bodies = 0, dynamic = 0, awake = 0, characters = 0, vehicles = 0, terrainTiles = 0;
    uint32_t inWater = 0, swimming = 0; // bodies and vehicles touching water; characters swimming
    uint32_t ragdolls = 0, ragdollBodies = 0;
    float ms = 0; // last frame's simulation time
};

class Physics {
public:
    Physics();
    ~Physics();

    void step(World& world, Assets& assets, float dt);
    void clear(); // remove every body and character (they are recreated from components)

    std::optional<RayHit> raycast(float3 origin, float3 dir, float maxDist, uint64_t ignoreEntity = 0,
                                  bool staticOnly = false) const; // staticOnly: terrain and static bodies
    // Safe fraction along a camera boom, including the near plane's clearance.
    float cameraSweep(float3 start, float3 delta, float radius, uint64_t ignoreEntity) const;
    // Moving bodies and vehicles overlapping an upright capsule standing at `feet`: entity and body position each.
    std::vector<std::pair<uint64_t, float3>> overlapsUpright(float3 feet, float radius, float height,
                                                             uint64_t ignoreEntity = 0) const;
    bool addImpulse(uint64_t entity, float3 impulse);
    bool setVelocity(uint64_t entity, float3 v);
    std::optional<float3> velocity(uint64_t entity) const;

    void control(uint64_t entity, const CharacterControl& c);
    // Root motion (engine/anim): for the next step() the character moves at `velocity` (world, horizontal; gravity
    // still applies) and turns at `yawRate` degrees/s instead of following its control. Set it every frame it applies.
    void rootMotion(uint64_t entity, float3 velocity, float yawRate);
    void drive(uint64_t entity, const VehicleControl& c); // a vehicle prop's entity
    VehicleState vehicle(uint64_t entity, bool wheels = false) const;
    CharacterState character(uint64_t entity) const;

    std::vector<PhysicsEvent> takeEvents();

    // Ragdolls. start: one body per plan part, placed at `pose` (world, rigid) and moving at `vel`. The entity's
    // character controller should be out of physics meanwhile (the Ragdolled tag does that).
    std::string startRagdoll(uint64_t entity, const std::shared_ptr<const RagdollPlan>& plan,
                             const std::vector<BodyPose>& pose, const std::vector<float3>& vel);
    void stopRagdoll(uint64_t entity);
    bool ragdollPose(uint64_t entity, std::vector<BodyPose>& pose, float& maxSpeed) const; // world, per part
    bool ragdollImpulse(uint64_t entity, int part, float3 impulse);                       // part -1: all, by mass
    struct RagdollBody {
        BodyPose pose;
        float3 velocity, angular; // m/s, rad/s
    };
    bool ragdollBodies(uint64_t entity, std::vector<RagdollBody>& out) const;
    // Muscles: drive each joint toward `target` (a rotation per part, all in one space, e.g. model space) with
    // strength `tone` per part (1 holds what hangs below the joint out level, twice over; 0 = limp, joint friction
    // only; up to 10, e.g. legs carrying the whole body).
    void ragdollDrive(uint64_t entity, const std::vector<quat>& target, const std::vector<float>& tone);
    void ragdollAddVelocity(uint64_t entity, int part, float3 linear, float3 angular);
    PhysicsStats stats() const;

    // Static collision geometry (terrain and static bodies) for the navmesh. Appends world-space triangles
    // (3 vertices each) touching the box; `terrain` gets one flag per triangle. Main thread, between steps.
    void collectStatic(float3 boxMin, float3 boxMax, std::vector<float3>& tris, std::vector<uint8_t>& terrain) const;
    // Boxes where static geometry appeared, moved or went away since the last call; `all` = the terrain changed.
    struct StaticChanges {
        bool all = false;
        std::vector<std::pair<float3, float3>> boxes;
    };
    StaticChanges takeStaticChanges();
    float3 gravity() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kairn
