#pragma once
// Saved games (docs/save.md): a snapshot of what play changed, written to a JSON file per slot in the user's save
// folder, and loaded by resetting the world to its start and applying the snapshot on top.
//
// What a snapshot holds: the game clock, the environment (time of day, weather), entities scripts spawned (their
// full props), scene and cell entities that move (characters, vehicles, dynamic/kinematic bodies: position, rotation,
// velocity), who is driving what, scene/cell entities scripts destroyed, and the main script's own table
// (on_save / on_load). Ambient pedestrians and traffic are regenerated, not saved. Platform-free.
#include <flecs.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>

namespace kairn {
class World;
class Physics;
struct EngineClock;
} // namespace kairn

namespace kairn::save {

void init(const std::filesystem::path& dir, const std::string& project);
const std::filesystem::path& dir();

// Writes slot (letters, digits, _ and -). `scriptData` is on_save()'s table (null: none). `info` describes the file.
std::string write(World& world, Physics& physics, const EngineClock& clock, const std::string& slot,
                  const nlohmann::json& opts, const nlohmann::json& scriptData, nlohmann::json& info);
std::string read(const std::string& slot, nlohmann::json& out); // parsed and checked
std::string remove(const std::string& slot);
nlohmann::json list(); // newest first: {slot, label, saved, game_time, bytes}

// Loading happens at the start of a frame, never inside a script call: requestLoad checks the file and queues it;
// the engine takes the request, resets the game, then calls apply. apply returns the script table for on_load.
std::string requestLoad(const std::string& slot);
std::optional<std::string> takeLoadRequest();
nlohmann::json apply(World& world, EngineClock& clock, const nlohmann::json& snapshot);

// Every frame after physics: velocities and driver seats wait for their bodies; entities in cells that weren't
// loaded yet are placed when they stream in; entities the game removed stay removed when their cell reloads.
void update(World& world, Physics& physics);
void noteDestroyed(flecs::entity e); // before a script destroys an entity: remembered if it came from a file
void clearSession();                 // a reset (or the load's own reset): nothing removed, nothing pending

std::string status(); // "" until something was saved or loaded
void noteLoaded(const std::string& slot, double ms);

} // namespace kairn::save
