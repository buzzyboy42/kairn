#include "world/world.h"

#include <cmath>
#include <vector>

namespace kairn {

World::World() {
    ecs_.component<Transform>();
    ecs_.component<Primitive>();
    ecs_.component<ModelRef>();
    ecs_.component<Material>();
    ecs_.component<Camera>();
    ecs_.component<SceneOwned>();
    ecs_.component<Body>();
    ecs_.component<Character>();
    ecs_.component<CellOwned>();
    ecs_.component<RoadPiece>();
    ecs_.component<Hidden>();
    ecs_.component<HlodProxy>();
    ecs_.component<Building>();
    ecs_.component<BuildingMesh>();
    ecs_.component<Grounded>();
    ecs_.component<Animator>();
    ecs_.component<Brain>();
    ecs_.component<Population>();
    ecs_.component<Vehicle>();
    ecs_.component<Driving>();
    ecs_.component<RagdollDesc>();
    ecs_.component<Ragdolled>();
    ecs_.component<GettingUp>();
    ecs_.component<Health>();
    ecs_.component<Dead>();
    ecs_.component<Simplified>();
    ecs_.component<Remote>();
    ecs_.component<NetSpawned>();
    ecs_.component<Armed>();
    ecs_.component<Attached>();
    ecs_.component<Traffic>();
    ecs_.component<Water>();
    ecs_.component<Sound>();
    ecs_.component<NavAgent>();
}

bool World::snapToGround(flecs::entity e) {
    Grounded* g = e.try_get_mut<Grounded>();
    Transform* t = e.try_get_mut<Transform>();
    if (!g || !t) return false;
    if (!terrain) {
        t->pos.y = g->offset;
        g->revision = 0;
        return false;
    }
    t->pos.y = terrain->heightAt(t->pos.x, t->pos.z) + g->offset;
    g->revision = terrain->revision;
    e.modified<Transform>();
    return true;
}

void World::snapAllToGround() {
    uint64_t rev = terrain ? terrain->revision : 0;
    std::vector<flecs::entity> todo;
    ecs_.each([&](flecs::entity e, const Grounded& g) {
        if (g.revision != rev) todo.push_back(e);
    });
    for (flecs::entity e : todo) snapToGround(e);
}

flecs::entity World::activeCamera() const {
    flecs::entity chosen;
    ecs_.each([&](flecs::entity e, const Transform&, const Camera&) {
        if (!chosen || e.name() == "camera") chosen = e;
    });
    return chosen;
}

flecs::entity World::find(const std::string& name) const {
    // M0/M1: flat names. Hierarchical "district/block/prop" paths arrive with cells in M3.
    return ecs_.lookup(name.c_str());
}

flecs::entity World::spawn(const std::string& name) {
    flecs::entity e = find(name);
    if (!e) e = ecs_.entity(name.c_str());
    if (!e.has<Transform>()) e.set<Transform>({});
    return e;
}

size_t World::entityCount() const {
    size_t n = 0;
    ecs_.each([&](flecs::entity, const Transform&) { ++n; });
    return n;
}

void Environment::advance(float dt) {
    if (timeScale != 0) {
        time = std::fmod(time + dt * timeScale / 3600.f, 24.f);
        if (time < 0) time += 24.f;
    }
    // Weather: blend toward the targets (fog in extinction, so "no fog" blends smoothly).
    auto ext = [](float vis) { return vis > 0 ? 3.912f / vis : 0.f; };
    float k = !weatherStarted || weatherTransition <= 0 ? 1.f : std::min(1.f, dt * 3.f / weatherTransition);
    if (!weatherStarted && target.rain > 0.02f) wetness = std::max(wetness, std::min(1.f, target.rain * 1.5f)); // starts wet
    weatherStarted = true;
    clouds += (target.clouds - clouds) * k;
    rain += (target.rain - rain) * k;
    haze += (target.haze - haze) * k;
    float e = ext(fogVisibility) + (ext(target.fogVisibility) - ext(fogVisibility)) * k;
    fogVisibility = e > 1e-5f ? 3.912f / e : 0.f;
    if (k >= 1.f || std::abs(target.rain - rain) < 1e-4f) rain = target.rain;
    if (rain > 0.02f) wetness = std::min(1.f, wetness + dt * (0.3f + rain) / 60.f);
    else wetness = std::max(0.f, wetness - dt / 300.f);
    // Lightning in storms: a flash every 5-20 s that fades within half a second.
    lightning = std::max(0.f, lightning - dt * 4.f);
    if (weather == "storm" && rain > 0.6f) {
        lightningTimer -= dt;
        if (lightningTimer <= 0) {
            uint32_t h = (++lightningCount * 2654435761u) ^ 0x9e3779b9u;
            h ^= h >> 15;
            h *= 0x2c1b3c6du;
            lightning = 0.6f + (h & 255) / 640.f;
            lightningTimer = 5.f + (float)((h >> 8) % 1500) / 100.f;
        }
    }
}

bool Environment::applyWeatherPreset(const std::string& name) {
    struct P { const char* name; WeatherTargets t; };
    static const P presets[] = {
        {"clear", {0.3f, 0, 0, 1.0f}},       {"cloudy", {0.6f, 0, 0, 1.2f}},   {"overcast", {0.92f, 0, 4000, 1.6f}},
        {"rain", {0.96f, 0.6f, 1500, 2.0f}}, {"storm", {1.0f, 1.0f, 700, 2.6f}}, {"fog", {0.6f, 0, 120, 1.5f}},
    };
    for (const P& p : presets)
        if (name == p.name) {
            weather = name;
            target = p.t;
            return true;
        }
    return false;
}

void Environment::solarAngles(float& el, float& az) const {
    if (sunPinned) {
        el = sunElevation;
        az = sunAzimuth;
        return;
    }
    // Simple solar position: declination from day of year, hour angle from local solar time.
    double decl = -23.44 * kDegToRad * std::cos(2.0 * kPi / 365.0 * (dayOfYear + 10.0));
    double hour = (time - 12.0) * 15.0 * kDegToRad;
    double lat = latitude * kDegToRad;
    double sinEl = std::sin(lat) * std::sin(decl) + std::cos(lat) * std::cos(decl) * std::cos(hour);
    el = (float)(std::asin(std::clamp(sinEl, -1.0, 1.0)) * kRadToDeg);
    double a = std::atan2(-std::sin(hour) * std::cos(decl),
                          std::sin(decl) * std::cos(lat) - std::cos(decl) * std::sin(lat) * std::cos(hour));
    az = (float)std::fmod(a * kRadToDeg + 360.0, 360.0);
}

float3 Environment::sunDirection() const {
    float el, az;
    solarAngles(el, az);
    el *= kDegToRad;
    az *= kDegToRad;
    return {std::cos(el) * std::sin(az), std::sin(el), -std::cos(el) * std::cos(az)};
}

} // namespace kairn
