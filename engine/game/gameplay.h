#pragma once
// Built-in gameplay glue: player characters move from input actions, and cameras with `follow` run a
// third/first person rig (orbit with look input, pulled in by walls). `interact` gets the player into the nearest
// vehicle and out again; while driving, move_y is throttle/brake/reverse, move_x steers, jump is the handbrake and
// the camera follows the vehicle. A player with a `weapon` aims (over the shoulder, facing where the camera looks),
// fires and reloads (engine/combat). Platform-free.
#include <string>
#include <unordered_map>

namespace kairn {

class Input;
class Physics;
class World;

class Gameplay {
public:
    // Before physics: look input turns the camera rig; player characters get move/jump/sprint.
    void update(World& world, Input& input, Physics& physics, float dt);
    // After physics: place following cameras.
    void updateCameras(World& world, Physics& physics, float dt);

    bool freeCamera = false;                  // F1: the fly camera owns the view, player input is off
    bool cinematic = false;                   // a cutscene runs: players stand (or are walked by it), no look input
    // Turns the follow rig of the active camera to this view (after a cutscene, so play goes on facing the same way).
    void alignRig(World& world, float yaw, float pitch);
    bool followActive(World& world) const;    // the active camera follows an entity (and not freeCamera)
    std::string cameraStatus(World& world) const;
    void reset() { rigs_.clear(); }

private:
    struct Rig {
        float yaw = 0, pitch = 0, dist = 0;
        float headYaw = 0, headPitch = 0;
        float lookIdle = 0; // seconds without look input (in a vehicle the rig swings back behind it)
        bool aiming = false; // the target aims a weapon: over-the-shoulder view
        float aimBlend = 0;
        float lowBlend = 0, runBlend = 0, followY = 0;
        bool trackingHeight = false;
        bool init = false;
    };
    Rig& rigFor(World& world, uint64_t camera);
    std::unordered_map<uint64_t, Rig> rigs_;
};

} // namespace kairn
