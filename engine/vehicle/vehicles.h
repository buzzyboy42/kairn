#pragma once
// Vehicles (the `vehicle` prop) beyond the physics: their wheels posed from the simulation, the player getting in
// and out, and AI traffic on the roads (traffic.cpp). Platform-free.
#include "core/math.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kairn {

class World;
class Physics;
class Assets;

namespace vehicles {

// After physics: pose each vehicle model's wheel joints (GPU skinning, and ray tracing near the camera).
void poseWheels(World& world, Physics& physics, Assets& assets);

// The player gets in (nearest free vehicle within reach) or out. Returns "" or why not.
// Others sit in `seat` (0 drives, 1 front passenger, 2-3 behind; -1 = the first free one; the player only drives).
std::string enter(World& world, Physics& physics, uint64_t character, uint64_t vehicle = 0, int seat = -1);
std::string exit(World& world, Physics& physics, uint64_t character);

struct TrafficStats {
    uint32_t cars = 0, target = 0, lanes = 0, junctions = 0, waiting = 0;
    uint32_t full = 0, simplified = 0, virtualCars = 0; // levels of detail (virtual: no entity, out of sight)
    float laneKm = 0;
    float ms = 0; // per frame, smoothed
};
// Traffic prop: spawn/remove AI cars near the focus and drive them along the road lanes.
void updateTraffic(World& world, Physics& physics, float3 focus, float dt);
const TrafficStats& trafficStats();
bool isTraffic(uint64_t entity);   // driven by the traffic AI
float trafficSpeed(uint64_t entity); // a simplified traffic car's speed, m/s (it has no physics vehicle)
std::string trafficState(uint64_t entity); // what a traffic car is doing, e.g. "stopped behind traffic_3 (2 m ahead)"
void releaseTraffic(uint64_t entity); // stop the AI driving it (the player took it)
// Road lanes (built by updateTraffic from the scene's roads): a route along the lanes from near `from` (heading
// `fromDir`) to near `to`, as points; a random lane point between minDist and maxDist from center, and its direction.
bool roadRoute(float2 from, float2 fromDir, float2 to, std::vector<float2>& out);
bool roadSpot(float2 center, float minDist, float maxDist, float2& pos, float2& dir);

// Pursuit (pursuit.cpp): an AI driver chasing an entity (a character, or the car it is in). Styles: "ram" drives
// into it, "block" cuts in front of it, "follow" keeps behind it. The car needs someone in its driver's seat.
struct PursuitOptions {
    std::string style = "ram";
    float speed = 24;         // m/s at most
};
std::string pursue(World& world, uint64_t vehicle, uint64_t target, const PursuitOptions& o); // "" or why not
void stopPursuit(uint64_t vehicle);
bool isPursuing(uint64_t vehicle);
std::string pursuitState(uint64_t vehicle); // what it is doing, e.g. "chasing player (62 m, by road)"
void updatePursuits(World& world, Physics& physics, float dt);
uint32_t pursuitCount();

} // namespace vehicles
} // namespace kairn
