#pragma once
// Skeletal animation: samples and blends a model's clips for every entity with an `animation` prop (Animator) and
// leaves the joint matrices on the Animator for the renderer's GPU skinning. See docs/animation.md.
#include "core/math.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kairn {

class World;
class Assets;
class Physics;
struct SkinData;

struct AnimationStats {
    uint32_t animated = 0; // entities posed this frame
    uint32_t joints = 0;   // joint matrices computed
    uint32_t ik = 0;       // IK chains solved (feet, support hands, look-at)
    float ms = 0;          // CPU time of the last update
};

namespace animation {

// Advances every Animator by dt seconds (in parallel on the job system), IK included (physics for the ground
// under feet). Main thread.
void update(World& world, Assets& assets, Physics& physics, float dt);
const AnimationStats& stats();
// Model-space joint matrices of `clip` at `time` (ragdoll muscles aim for poses like this). False: no such clip.
bool sampleGlobalPose(const SkinData& sk, const std::string& clip, float time, std::vector<float4x4>& global);

} // namespace animation
} // namespace kairn
