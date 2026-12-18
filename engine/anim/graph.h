#pragma once
// Animation graphs (docs/animation.md, "Graphs"): a project JSON file of layers, each a state machine whose states
// play a clip or a blend space, with transitions on conditions over parameters (built-ins like speed, plus ones that
// scripts set or trigger). Layers above the base apply to part of the skeleton (a mask), over it or added to it.
// A state can drive the entity with its clip's root motion.
#include "core/math.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace kairn {
struct SkinData;
}

namespace kairn::anim {

struct Pose;

// A condition: an OR of ANDs of terms like `speed > 2`, `aiming`, `not finished`. Empty: always true.
struct Cond {
    struct Term {
        std::string param;
        enum Op { Truthy, Not, Lt, Le, Gt, Ge, Eq, Ne } op = Truthy;
        float value = 0;
    };
    std::vector<std::vector<Term>> any;
};

struct BlendPoint {
    float x = 0, y = 0;
    std::string clip;
};

struct GState {
    std::string name;
    std::string clip;                // a clip state, or
    std::vector<BlendPoint> points;  // a blend space (1D: x only, sorted)
    std::string bx, by;              // blend parameters (by "" = 1D)
    bool empty = false;              // plays nothing: on a layer above the base, the pose below shows through
    bool loop = true, sync = true, matchSpeed = false, rootMotion = false;
    float speed = 1;
    std::string speedParam;          // playback rate times this parameter
};

struct GTransition {
    int from = -1;                   // -1 = any state
    int to = 0;
    Cond when;
    float fade = 0.2f;
    std::vector<std::string> triggers; // triggers its condition uses (consumed when it fires)
};

struct GLayer {
    std::string name, mask;          // mask: a joint; the layer poses it and everything below it ("" = all)
    bool additive = false;
    float weight = 1;
    std::string weightParam;         // weight times this parameter
    std::vector<GState> states;
    std::vector<GTransition> transitions;
    int start = 0;
};

struct Graph {
    std::string path;
    std::vector<GLayer> layers;
    std::unordered_map<std::string, int> kinds;     // declared params: 0 number, 1 bool, 2 trigger
    std::unordered_map<std::string, float> defaults;
};

// Built-in parameters (measured each frame; scripts can't set them).
inline constexpr const char* kBuiltinParams[] = {"speed", "forward", "strafe", "turn", "grounded", "aiming", "time",
                                                 "finished"};

void setProject(const std::filesystem::path& dir);
// A graph file under the project, cached and reloaded when it changes on disk (checked at most twice a second).
// Main thread. nullptr with `error` set when it can't be read or is invalid.
std::shared_ptr<const Graph> load(const std::string& rel, std::string& error);

// Per-entity graph state.
struct LayerRun;
struct GraphRun {
    std::shared_ptr<const Graph> graph;
    uint64_t modelSerial = 0;
    std::vector<std::unique_ptr<LayerRun>> layers;
    std::vector<std::vector<int>> clipIndex;  // per layer*state: clip indices (clip state: 1; blend: per point)
    std::vector<std::vector<uint8_t>> masks;  // per layer: joints it poses
    std::string error;                        // e.g. a clip the model doesn't have
    GraphRun();
    ~GraphRun();
};

struct Inputs {
    float dt = 0;
    float speed = 0, forward = 0, strafe = 0, turn = 0, aiming = 0;
    bool grounded = true;
    const std::unordered_map<std::string, float>* params = nullptr;   // set by scripts
    std::unordered_map<std::string, float>* triggers = nullptr;       // pending triggers (consumed here)
    int rootJoint = -1;
};

struct Outputs {
    float3 rootDelta;      // model space: how far root motion moved the entity this frame
    float rootWeight = 0;  // how much of the pose is a root-motion state
    int clip = -1;         // the base layer's dominant clip (anim.state)
    float clipTime = 0;
    bool finished = false;
};

// In a pose job: evaluates the graph into `pose` (a local pose; `tmp` is scratch).
void evaluate(const SkinData& sk, uint64_t modelSerial, GraphRun& run, const Inputs& in, Pose& pose, Outputs& out);

// For anim.state: each layer's state name, seconds in it and current weight.
struct LayerReport {
    std::string layer, state;
    float time = 0, weight = 0;
};
std::vector<LayerReport> report(const GraphRun& run);

} // namespace kairn::anim
