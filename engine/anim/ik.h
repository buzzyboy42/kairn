#pragma once
// Inverse kinematics on top of the animated pose (docs/animation.md, "IK"): feet that sit on the ground (the hips
// drop to the lower foot), a support hand that holds the weapon's grip, and heads that look at a point. Limbs are
// found by joint names, so any humanoid rig works: thigh / upper leg, shin / calf / lower leg, foot; upper arm,
// forearm / lower arm, hand; head, neck. Sides come from the rest pose (models face -Z, so +X is the right side).
#include "core/math.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace kairn {

class World;
class Physics;
struct SkinData;
struct Animator;

namespace ik {

// The limbs of one skeleton (-1 = not found). Index 0 is the left side, 1 the right.
struct Rig {
    int hips = -1, chest = -1, neck = -1, head = -1;
    int thigh[2] = {-1, -1}, shin[2] = {-1, -1}, foot[2] = {-1, -1};
    int upperArm[2] = {-1, -1}, forearm[2] = {-1, -1}, hand[2] = {-1, -1};
    float ankle[2] = {0, 0};       // rest height of each ankle above the model origin (the soles)
    quat headRest;                 // the head's model-space rotation at rest (its forward is model -Z)
    bool legs() const { return foot[0] >= 0 && foot[1] >= 0 && shin[0] >= 0 && shin[1] >= 0 && thigh[0] >= 0 && thigh[1] >= 0; }
};

// The rig of a skeleton, found once per model (thread-safe).
std::shared_ptr<const Rig> rigFor(const SkinData& sk, uint64_t modelSerial);

// Main thread, before the pose jobs: ground under each character's feet (physics rays), look-at targets, weights.
// `eye` is where the camera is: feet IK runs only within kFeetRange of it.
void prepare(World& world, Physics& physics, float3 eye);
constexpr float kFeetRange = 45.f;

// In a pose job: applies IK to a local pose (t / r / s per joint, parents first) in place. `global` returns the
// final model-space joint transforms.
void apply(const SkinData& sk, const Rig& rig, Animator& an, float dt, std::vector<float3>& t, std::vector<quat>& r,
           const std::vector<float3>& s, std::vector<float4x4>& global);

// Model-space joint transforms of a local pose.
void globals(const SkinData& sk, const std::vector<float3>& t, const std::vector<quat>& r, const std::vector<float3>& s,
             std::vector<float4x4>& out);

} // namespace ik
} // namespace kairn
