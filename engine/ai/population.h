#pragma once
// Ambient population (the `population` prop): keeps a number of brained characters walking near the camera
// inside an area, spawning them on the navmesh (off roads) and removing those the camera has left behind.
#include "core/math.h"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>

namespace kairn {

class World;

namespace population {

struct Stats {
    uint32_t alive = 0, target = 0;     // entities, and how many people the areas near the camera want
    uint32_t full = 0, simplified = 0;  // entities by level of detail
    uint32_t virtualOut = 0, indoors = 0; // routine areas: people without an entity, outdoors / in buildings
    float ms = 0;                         // per frame, smoothed
};

void update(World& world, float3 focus, float dt);
const Stats& stats();
bool isMember(uint64_t entity); // spawned by a population (ambient: saves leave them out)
// A routine member's plan (npc:routine()): {activity = "home" | "work" | "lunch" | "out", goal = {x, y, z},
// inside = bool (goal is a building's door), place?, home?, work?}; null if it has no routine.
nlohmann::json routine(World& world, uint64_t entity);
// At its building's door: into it (the entity goes; the person stays, indoors). "" or why not.
std::string goInside(World& world, uint64_t entity);

} // namespace population
} // namespace kairn
