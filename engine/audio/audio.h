#pragma once

// Audio (docs/audio.md): a mixer on miniaudio with buses, 3D sound through Steam Audio (HRTF or speaker panning,
// air absorption, occlusion through walls and hills, a listener reverb estimated from the surroundings), streamed
// music, and the sounds the world makes by itself: `sound` props (point sources and ambience zones), car engines
// from rpm, footsteps by surface, impacts, splashes, rain, wind and thunder.
//
// The main thread decides what plays and how (update); the device's audio thread only mixes. Nothing here blocks
// the main thread on the audio thread. Only audio.cpp includes miniaudio and Steam Audio.

#include "core/math.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

namespace kairn {
class World;
class Physics;
}

namespace kairn::audio {

// Opens the output device. `settings` is project.json "audio" (same keys as settings(), plus "buses").
// Without a device (or Steam Audio) the engine runs silent and status says why.
void init(const std::filesystem::path& projectDir, const nlohmann::json& settings);
void shutdown();

// Once per frame after the simulation and cameras. `paused`: world sounds hold, music and ui keep going.
void update(World& world, const Physics& physics, float dt, bool paused);

// Physics contacts and landings (engine.cpp forwards them): impact sounds by speed and what hit.
void contact(World& world, uint64_t a, uint64_t b, float3 pos, float speed);
void landed(World& world, uint64_t entity, float speed);

// The `status` line.
std::string status();

// ---- script API (engine/script/script.cpp binds these as the Luau `audio` library). Errors are returned. ----
// clip: a project file (wav, flac, mp3, ogg) or a generated "#name". opts: pos {x,y,z} | entity "name" (follows it) |
// neither (2D), volume, pitch, range, loop, bus, delay.
std::string play(const std::string& clip, const nlohmann::json& opts, uint32_t& id);
bool stop(uint32_t id, float fade);
std::string set(uint32_t id, const nlohmann::json& opts);
// Streams a file on the music bus, cross-fading from what was playing; empty path fades music out.
std::string music(const std::string& path, const nlohmann::json& opts);
std::string bus(const std::string& name, const nlohmann::json* opts, nlohmann::json& out);
std::string settings(const nlohmann::json* opts, nlohmann::json& out);
nlohmann::json state();
// Records the master mix for `seconds` into a WAV file (path relative to the project unless absolute).
std::string capture(float seconds, const std::string& path);

} // namespace kairn::audio
