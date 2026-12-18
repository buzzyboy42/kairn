#pragma once
// The director: what the view does beyond the gameplay camera rig, and cutscenes (docs/cinematics.md).
//
// - Camera effects any script can use: shake (impacts, handheld drift), a scripted shot that holds the view
//   (a fixed point or a spline path, looking at a point, an entity or along the path) and blends in and out,
//   fades, letterbox bars and subtitles.
// - Cutscenes: JSON files in <project>/cutscenes/ with camera shots and timed events (actors walk, play clips,
//   change props, spawn; subtitles, sounds, shakes, fades, calls into Luau). They play in the running world
//   (traffic and pedestrians keep going), take the player's control, and can be skipped.
//
// Frame: update() before physics (cutscene time, events, actors), updateView() after the camera rig (the final
// view on the active camera, the overlay). Platform-free.
#include "core/math.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace kairn {
class Gameplay;
class Input;
class Physics;
class World;
} // namespace kairn

namespace kairn::director {

struct Pose {
    float3 pos;
    quat rot;
    float fov = 60;
    float focus = 0, aperture = 0; // depth of field: m (0 = autofocus), f-number (0 = none)
};

void init(const std::filesystem::path& projectDir);

// --- camera effects ---
// amount 0-1 (0.1 a gun, 0.4 a big hit, 1 an explosion next to you), duration seconds, freq Hz (low = sway).
void shake(float amount, float duration, float freq);
// A scripted shot (same fields as a cutscene shot): holds the view until release() or the next shot.
std::string shot(World& world, const nlohmann::json& spec);
void release(float blend);
void fade(float to, float seconds, float3 color); // 0 clear, 1 the colour
void letterbox(float to, float seconds);         // 0 none, 1 cinema bars (2.39:1)
void say(const std::string& who, const std::string& text, float seconds); // subtitle; empty text clears

// --- cutscenes ---
// opts {start = seconds (seek: earlier events apply at once)}. Errors name the file and field.
std::string play(World& world, Physics& physics, const std::string& name, const nlohmann::json& opts);
void stop(World& world, Physics& physics, bool skipped);
bool active(); // a cutscene runs: the player has no control
nlohmann::json state(World& world);
std::vector<std::string> list();
// The camera of cutscene `name` at `t` seconds, from where things are now, without playing it (look storyboards).
std::string preview(World& world, const std::string& name, float t, Pose& out);

void update(World& world, Physics& physics, Input& input, Gameplay& game, float dt);
void updateView(World& world, Gameplay& game, float dt);
void clear(World& world); // game reset: no cutscene, no shot, effects off

struct Event {
    std::string kind; // "start", "end" (args.skipped), "call" (fn, args)
    std::string name; // cutscene
    std::string fn;
    nlohmann::json args;
};
std::vector<Event> takeEvents();
std::string status(); // the `status` line; "" when idle
float lastCutsceneMs();

} // namespace kairn::director
