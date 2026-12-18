#pragma once
// Props: the one text representation of entities and the environment.
// Scene files, Luau (world.spawn/set/get), and MCP tools all go through these functions,
// so they accept and return exactly the same fields. See docs/scene.md.
#include "world/world.h"

#include <nlohmann/json.hpp>

#include <string>

namespace kairn {

// Apply props to an entity. Returns "" on success or a one-line error naming the bad field
// and listing valid ones. Applies nothing if any field is invalid.
std::string applyProps(World& world, flecs::entity e, const nlohmann::json& props);
// Remove everything props can set (back to a bare Transform at the origin).
void resetProps(flecs::entity e);
nlohmann::json getProps(const World& world, flecs::entity e);

std::string applyEnv(Environment& env, const nlohmann::json& props);
nlohmann::json getEnv(const Environment& env);

// Terrain settings (scene file "terrain", Luau terrain.settings, MCP edit). Merges into `d`; "" on success.
std::string applyTerrain(TerrainDesc& d, const nlohmann::json& props);
// Streaming settings (scene file "streaming"): {cell_size, radius, budget_ms}.
std::string applyStreaming(StreamingSettings& s, const nlohmann::json& props);
nlohmann::json getStreaming(const StreamingSettings& s);
// Scene section "roads": {name: {points, width, surface}}. Replaces `roads` on success; null entries are skipped.
std::string applyRoads(std::vector<RoadDesc>& roads, const nlohmann::json& section);
nlohmann::json getRoads(const std::vector<RoadDesc>& roads);
nlohmann::json getTerrain(const TerrainDesc& d);

} // namespace kairn
