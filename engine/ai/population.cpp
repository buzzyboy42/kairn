// Ambient population (the `population` prop, docs/ai.md). Each entity with the prop owns people named <entity>_<n>.
//
// Levels of detail. A person is one of:
//   full        a character with a controller in physics, its brain stepped every frame (near the camera: `full` m,
//               or in the player's line of fire while they aim);
//   simplified  the same entity tagged Simplified: no controller (its crowd agent moves it, engine/ai/nav.cpp), the
//               brain stepped a quarter as often (engine/script/script.cpp);
//   virtual     no entity at all: a record that walks in a straight line between places, a few times a second
//               (routine areas only; beyond kSpawnRange, or indoors).
//
// Without `routine`, the area keeps `count` people near the camera as before: spawned on the navmesh (off roads)
// within kSpawnRange of the focus, no closer than kHideRange once filled, removed beyond kDespawnRange.
//
// With `routine`, `count` people live in the area. Their homes are pitched-roof buildings, their workplaces the
// flat-roofed ones, found as the cells holding them load (each building's door is the middle of the wall that
// faces the navmesh best). Each person has a day: home until they leave (6:30-9:30), work, lunch outside for some,
// work again, then out (16:00-18:30) until they go home (19:00-23:30; a few stay out past midnight). Indoors they
// are virtual and invisible; outdoors near the camera they are entities whose brain asks `npc:routine()` where to
// go, and `npc:go_inside()` at the door makes them virtual again. Killed people are replaced from outside the view.
#include "ai/population.h"

#include "ai/nav.h"
#include "core/log.h"
#include "world/props.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <random>
#include <unordered_map>
#include <vector>

namespace kairn::population {
namespace {
using json = nlohmann::json;

constexpr float kSpawnRange = 90.f;    // entities within this of the focus
constexpr float kHideRange = 35.f;     // and (out in the open) no closer than this once the area has been filled
constexpr float kDespawnRange = 130.f; // back to virtual (or removed) beyond this
constexpr float kFullHysteresis = 8.f; // a full member turns simplified only this much beyond `full`
constexpr float kAimRange = 150.f;     // members this close to the player's line of fire are full (bullets hit them)
constexpr int kSpawnsPerFrame = 3;
constexpr float kVirtualStep = 0.5f;   // s between virtual updates
constexpr float kWalk = 1.35f;         // m/s, virtual walking

struct Place {
    std::string building; // entity name
    float3 door;          // on the navmesh outside (or the wall's middle, before the navmesh is there)
    bool home = true;     // pitched roof: a house; flat: a workplace
};

struct Person {
    uint64_t entity = 0;  // 0 = virtual
    uint32_t number = 0;  // name: <area>_<number>
    float3 pos;
    float4 tint;
    int home = -1, work = -1;      // places
    float leave = 8, lunch = 12.5f, back = 17, bed = 22; // hours; bed may pass 24
    bool lunchOut = false;
    int inside = -1;      // the place it is in (-1: outdoors)
    int target = -1;      // the place it is walking to (-1: strolling)
    float3 goal;          // where it is walking (a door, or a stroll point)
    bool hasGoal = false;
    bool exited = false;  // just came out of a door: may appear close to the camera
    const char* activity = "out";
};

struct Area {
    uint32_t revision = 0;
    std::vector<Person> people;
    std::vector<Place> places;
    std::unordered_map<std::string, int> placeOf; // building name -> place
    uint32_t next = 0;    // name counter
    bool filled = false;  // reached its count once (non-routine)
    bool broken = false;  // a spawn failed: wait for the prop to change
    float virtualClock = 0, placeClock = 0;
};

std::unordered_map<uint64_t, Area> g_areas;
std::unordered_map<uint64_t, std::pair<uint64_t, size_t>> g_memberOf; // entity -> (area, person)
// The killed (Dead tag): no longer members (the area spawns someone else, out of sight); the body stays a while.
struct Body {
    uint64_t id;
    float age = 0;
};
std::vector<Body> g_bodies;
std::vector<uint64_t> g_wentInside; // members that went into a building this frame (removed at the next update)
constexpr float kBodyLife = 90.f;
Stats g_stats;
std::mt19937 g_rng(777);
float frand() { return std::uniform_real_distribution<float>(0.f, 1.f)(g_rng); }
float frange(float a, float b) { return a + (b - a) * frand(); }

float distXZ(float3 a, float3 b) { return std::hypot(a.x - b.x, a.z - b.z); }

// Clothing-ish tints: muted, varied.
float4 randomTint() {
    static const float4 kTints[] = {{0.55f, 0.25f, 0.2f, 1},  {0.2f, 0.3f, 0.5f, 1},   {0.25f, 0.4f, 0.25f, 1},
                                    {0.6f, 0.55f, 0.45f, 1},  {0.35f, 0.35f, 0.38f, 1}, {0.7f, 0.6f, 0.25f, 1},
                                    {0.45f, 0.3f, 0.45f, 1},  {0.15f, 0.15f, 0.18f, 1}, {0.75f, 0.75f, 0.72f, 1}};
    float4 c = kTints[g_rng() % std::size(kTints)];
    float k = 0.85f + 0.3f * frand();
    return {c.x * k, c.y * k, c.z * k, 1};
}

void despawn(World& world, uint64_t id) {
    g_memberOf.erase(id);
    flecs::entity e(world.ecs(), id);
    if (e.is_alive()) e.destruct();
}

// --- places ---------------------------------------------------------------------------------------------------

// Buildings in the area that loaded since last time become places (kept when their cell unloads).
void findPlaces(World& world, Area& a, float3 center, float radius) {
    world.ecs().each([&](flecs::entity e, const Building& b, const Transform& t) {
        if (!e.name() || distXZ(t.pos, center) > radius || b.desc.footprint.size() < 3) return;
        std::string name = e.name().c_str();
        if (a.placeOf.count(name)) return;
        // The door: the middle of the wall whose outside point is on the navmesh and nearest it (a street side).
        const auto& fp = b.desc.footprint;
        float2 c{0, 0};
        for (float2 p : fp) c = {c.x + p.x / fp.size(), c.y + p.y / fp.size()};
        float best = 1e9f;
        float3 door = t.pos;
        bool found = false;
        for (size_t i = 0; i < fp.size(); ++i) {
            float2 p = fp[i], q = fp[(i + 1) % fp.size()];
            float2 mid{(p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f}, out{mid.x - c.x, mid.y - c.y};
            float ol = std::max(std::hypot(out.x, out.y), 1e-3f);
            float2 local{mid.x + out.x / ol * 1.2f, mid.y + out.y / ol * 1.2f};
            float3 w = t.pos + t.rot.rotate(float3{local.x, 0, local.y});
            float3 on;
            float d = 1e8f;
            if (nav::nearestPoint(w, 3.f, on)) d = distXZ(on, w);
            if (!found || d < best) best = d, door = d < 1e7f ? on : w, found = true;
        }
        a.placeOf[name] = (int)a.places.size();
        a.places.push_back({name, door, b.desc.roof != RoofKind::Flat});
    });
}

int pickPlace(const Area& a, bool home, float3 near, float within) {
    std::vector<int> c;
    for (int i = 0; i < (int)a.places.size(); ++i)
        if (a.places[i].home == home && distXZ(a.places[i].door, near) <= within) c.push_back(i);
    if (c.empty())
        for (int i = 0; i < (int)a.places.size(); ++i)
            if (a.places[i].home == home) c.push_back(i);
    return c.empty() ? -1 : c[g_rng() % c.size()];
}

// --- routines --------------------------------------------------------------------------------------------------

void newPerson(World& world, Area& a, Person& p, float3 center, float radius) {
    p.number = a.next++;
    p.tint = randomTint();
    p.pos = nav::randomPoint(world, center, radius, false); // on the ground (navmesh where there is one)
    p.leave = frange(6.5f, 9.5f);
    p.lunch = frange(11.5f, 13.5f);
    p.lunchOut = frand() < 0.5f;
    p.back = frange(16.f, 18.5f);
    p.bed = frand() < 0.1f ? frange(24.f, 26.f) : frange(19.f, 23.5f); // a few stay out past midnight
}

// Where the schedule wants the person at hour h: a place to be inside (home/work), or out (-1).
int wanted(const Person& p, float h, const char*& activity) {
    float hh = h < 6 ? h + 24 : h; // the evening runs past midnight
    if (hh < p.leave || hh >= p.bed) return activity = "home", p.home;
    if (p.work >= 0 && hh < p.back) {
        if (p.lunchOut && hh >= p.lunch && hh < p.lunch + 0.75f) return activity = "lunch", -1;
        return activity = "work", p.work;
    }
    return activity = "out", -1;
}

// A walk around outdoors: somewhere 20-80 m off, near where the person is.
float3 strollPoint(World& world, float3 from, float3 center, float radius) {
    for (int i = 0; i < 4; ++i) {
        float3 pt = nav::randomPoint(world, from, 80.f, false);
        if (distXZ(pt, from) > 20.f && distXZ(pt, center) < radius) return pt;
    }
    float ang = frand() * 6.2831853f, r = frange(20.f, 60.f);
    float3 pt = from + float3{std::cos(ang) * r, 0, std::sin(ang) * r};
    if (distXZ(pt, center) > radius) pt = center + (pt - center) * (radius * 0.8f / std::max(distXZ(pt, center), 1.f));
    return pt;
}

// Decide where the person goes next (outdoors, or about to leave a building).
void plan(World& world, Area& a, Person& p, float hour, float3 center, float radius) {
    int want = wanted(p, hour, p.activity);
    if (want >= 0) {
        if (p.inside == want) return;
        if (p.inside >= 0) { // in the wrong building: out of its door first
            p.pos = a.places[p.inside].door;
            p.inside = -1;
            p.exited = true;
        }
        p.target = want;
        p.goal = a.places[want].door;
        p.hasGoal = true;
        return;
    }
    if (p.inside >= 0) {
        p.pos = a.places[p.inside].door;
        p.inside = -1;
        p.exited = true;
        p.hasGoal = false;
    }
    if (!p.hasGoal || p.target >= 0) {
        float3 near = p.activity == std::string_view("lunch") && p.work >= 0 ? a.places[p.work].door : p.pos;
        p.target = -1;
        p.goal = strollPoint(world, near, center, radius);
        p.hasGoal = true;
    }
}

// Virtual people walk straight to their goal; arriving at a door takes them inside.
void stepVirtual(World& world, Area& a, Person& p, float hour, float dt, float3 center, float radius) {
    plan(world, a, p, hour, center, radius);
    if (p.inside >= 0 || !p.hasGoal) return;
    float d = distXZ(p.pos, p.goal), step = kWalk * dt;
    if (d <= step + 0.5f) {
        p.pos = p.goal;
        if (p.target >= 0) p.inside = p.target, p.hasGoal = false;
        else p.hasGoal = false; // pick the next stroll point next time
        return;
    }
    float3 dir = (p.goal - p.pos) * (1.f / d); // (height too: the goal's is on the ground)
    p.pos = p.pos + float3{dir.x * step, (p.goal.y - p.pos.y) * std::min(1.f, step / d), dir.z * step};
}

json spawnProps(const Population& pop, float3 at, float4 tint) {
    json props = {{"model", pop.model},
                  {"pos", {at.x, at.y + 0.05f, at.z}},
                  {"rot", {0, frand() * 360.f, 0}},
                  {"character", json::object()},
                  {"animation", pop.animation},
                  {"material", {{"color", {tint.x, tint.y, tint.z, 1}}}},
                  {"brain", pop.vars == "{}" ? json(pop.brain) : json{{"type", pop.brain}, {"vars", json::parse(pop.vars)}}}};
    return props;
}

// Full or simplified, by distance to the focus and the player's line of fire.
struct Fire {
    bool on = false;
    float3 from, dir;
};

void setLevel(flecs::entity m, const Population& pop, float3 focus, const Fire& fire, Stats& st) {
    if (!m.is_alive() || m.has<Dead>() || m.has<Ragdolled>()) return;
    const Transform* t = m.try_get<Transform>();
    if (!t) return;
    float d = distXZ(t->pos, focus);
    bool simple = m.has<Simplified>();
    bool full = d < pop.full + (simple ? 0.f : kFullHysteresis);
    if (!full && fire.on && d < kAimRange) {
        float3 v = t->pos + float3{0, 1, 0} - fire.from;
        float along = dot(v, fire.dir);
        full = along > 0 && length(v - fire.dir * along) < 4.f + along * 0.08f;
    }
    if (full && simple) m.remove<Simplified>();
    else if (!full && !simple) m.add<Simplified>();
    (full ? st.full : st.simplified)++;
}

} // namespace

const Stats& stats() { return g_stats; }

void update(World& world, float3 focus, float dt) {
    auto t0 = std::chrono::steady_clock::now();
    Stats st;
    for (uint64_t id : g_wentInside) {
        flecs::entity m(world.ecs(), id);
        if (m.is_alive()) m.destruct();
    }
    g_wentInside.clear();
    std::erase_if(g_bodies, [&](Body& b) {
        b.age += dt;
        flecs::entity m(world.ecs(), b.id);
        if (!m.is_alive()) return true;
        const Transform* mt = m.try_get<Transform>();
        if (b.age < kBodyLife && mt && distXZ(mt->pos, focus) <= kDespawnRange) return false;
        m.destruct();
        return true;
    });
    // The player's line of fire while they aim: people in it are full characters (bullets hit them).
    Fire fire;
    world.ecs().each([&](flecs::entity e, const Character& c, const Transform& t) {
        if (!c.player || fire.on) return;
        if (const Armed* ar = e.try_get<Armed>(); ar && ar->aimHold > 0 && ar->hasAim) {
            fire.from = t.pos + float3{0, 1.5f, 0};
            float3 v = ar->aimPoint - fire.from;
            if (length(v) > 0.1f) fire.on = true, fire.dir = v * (1.f / length(v));
        }
    });
    float hour = world.env.time;
    std::vector<uint64_t> live;
    world.ecs().each([&](flecs::entity e, const Population& pop, const Transform& t) {
        live.push_back(e.id());
        Area& a = g_areas[e.id()];
        if (a.revision != pop.revision) { // changed: start over
            for (Person& p : a.people)
                if (p.entity) despawn(world, p.entity);
            a = Area{pop.revision};
        }
        std::string base = e.name().size() ? std::string(e.name().c_str()) : std::format("population{}", e.id());
        auto entityName = [&](const Person& p) { return std::format("{}_{}", base, p.number); };

        // Members: the dead leave (a body), the far go virtual (routine) or away, the rest get their level.
        for (size_t i = 0; i < a.people.size(); ++i) {
            Person& p = a.people[i];
            if (!p.entity) continue;
            flecs::entity m(world.ecs(), p.entity);
            if (!m.is_alive()) {
                g_memberOf.erase(p.entity);
                p.entity = 0;
                continue;
            }
            if (m.has<Dead>()) {
                g_bodies.push_back({p.entity});
                g_memberOf.erase(p.entity);
                p = Person{};
                newPerson(world, a, p, t.pos, pop.radius); // someone else takes their place (out of sight)
                p.entity = 0;
                continue;
            }
            const Transform* mt = m.try_get<Transform>();
            if (mt) p.pos = mt->pos;
            if (mt && distXZ(mt->pos, focus) <= kDespawnRange) {
                setLevel(m, pop, focus, fire, st);
                continue;
            }
            despawn(world, p.entity);
            p.entity = 0;
        }

        float d = distXZ(t.pos, focus);
        if (!pop.routine) {
            // Near the camera only: entities are the people (no records kept when they leave).
            std::erase_if(a.people, [](const Person& p) { return p.entity == 0; });
            while ((int)a.people.size() > pop.count) {
                despawn(world, a.people.back().entity);
                a.people.pop_back();
            }
            if (d > pop.radius + kSpawnRange || a.broken) {
                a.filled = false;
                st.alive += (uint32_t)a.people.size();
                return;
            }
            st.target += pop.count;
            int spawned = 0;
            for (int attempt = 0; attempt < kSpawnsPerFrame * 3 && (int)a.people.size() < pop.count &&
                                  spawned < kSpawnsPerFrame;
                 ++attempt) {
                float3 c = pop.radius < kSpawnRange ? t.pos : focus;
                float r = std::min(pop.radius, kSpawnRange);
                float3 pt = nav::randomPoint(world, c, r, false);
                float3 on;
                if (!nav::nearestPoint(pt, 1.5f, on)) continue; // no navmesh here yet
                if (distXZ(on, t.pos) > pop.radius || distXZ(on, focus) > kSpawnRange) continue;
                if (a.filled && distXZ(on, focus) < kHideRange) continue;
                Person p;
                p.number = a.next++;
                p.tint = randomTint();
                p.pos = on;
                flecs::entity m = world.spawn(entityName(p));
                if (std::string err = applyProps(world, m, spawnProps(pop, on, p.tint)); !err.empty()) {
                    m.destruct();
                    log::warn("ai", "population '{}': can't spawn a member: {} (hint: check the population's model and "
                                    "brain)", base, err);
                    a.broken = true;
                    break;
                }
                if (distXZ(on, focus) > pop.full) m.add<Simplified>();
                p.entity = m.id();
                a.people.push_back(p);
                g_memberOf[m.id()] = {e.id(), a.people.size() - 1};
                spawned++;
            }
            if ((int)a.people.size() >= pop.count) a.filled = true;
            st.alive += (uint32_t)a.people.size();
            for (size_t i = 0; i < a.people.size(); ++i) g_memberOf[a.people[i].entity] = {e.id(), i};
            return;
        }

        // Routine: everyone exists as a record; places come from the area's buildings as they load.
        st.target += pop.count;
        a.placeClock -= dt;
        if (a.placeClock <= 0) {
            a.placeClock = 2.f;
            size_t before = a.places.size();
            findPlaces(world, a, t.pos, pop.radius);
            if (a.places.size() != before)
                for (Person& p : a.people) { // homes and workplaces for those who had none
                    if (p.home < 0) p.home = pickPlace(a, true, p.pos, 1e9f);
                    if (p.work < 0 && frand() < 0.75f) p.work = pickPlace(a, false, p.pos, 1e9f);
                }
        }
        while ((int)a.people.size() < pop.count) {
            Person p;
            newPerson(world, a, p, t.pos, pop.radius);
            p.home = pickPlace(a, true, p.pos, 1e9f);
            p.work = frand() < 0.75f ? pickPlace(a, false, p.pos, 1e9f) : -1;
            // Start where the schedule says they are, so the town is right at once.
            int want = wanted(p, hour, p.activity);
            if (want >= 0) p.inside = want, p.pos = a.places[want].door;
            a.people.push_back(p);
        }
        while ((int)a.people.size() > pop.count) {
            if (a.people.back().entity) despawn(world, a.people.back().entity);
            a.people.pop_back();
        }
        a.virtualClock -= dt;
        bool stepNow = a.virtualClock <= 0;
        if (stepNow) a.virtualClock = kVirtualStep;
        int spawned = 0;
        for (size_t i = 0; i < a.people.size(); ++i) {
            Person& p = a.people[i];
            if (p.entity) {
                g_memberOf[p.entity] = {e.id(), i};
                st.alive++;
                continue;
            }
            if (stepNow) stepVirtual(world, a, p, hour, kVirtualStep, t.pos, pop.radius);
            if (p.inside >= 0) {
                st.indoors++;
                continue;
            }
            st.virtualOut++;
            // Outdoors and near: becomes an entity. Out in the open, not right in front of the camera.
            float pd = distXZ(p.pos, focus);
            if (pd > kSpawnRange || spawned >= kSpawnsPerFrame || a.broken) continue;
            if (a.filled && !p.exited && pd < kHideRange) continue;
            float3 on;
            if (!nav::nearestPoint(p.pos, 3.f, on)) continue; // no navmesh there yet
            flecs::entity m = world.spawn(entityName(p));
            if (std::string err = applyProps(world, m, spawnProps(pop, on, p.tint)); !err.empty()) {
                m.destruct();
                log::warn("ai", "population '{}': can't spawn a member: {} (hint: check the population's model and "
                                "brain)", base, err);
                a.broken = true;
                break;
            }
            if (pd > pop.full) m.add<Simplified>();
            p.entity = m.id();
            p.pos = on;
            p.exited = false;
            g_memberOf[m.id()] = {e.id(), i};
            st.virtualOut--;
            st.alive++;
            spawned++;
        }
        a.filled = true;
    });
    // Population props removed: remove their members.
    for (auto it = g_areas.begin(); it != g_areas.end();) {
        if (std::find(live.begin(), live.end(), it->first) == live.end()) {
            for (Person& p : it->second.people)
                if (p.entity) despawn(world, p.entity);
            it = g_areas.erase(it);
        } else {
            ++it;
        }
    }
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    st.ms = g_stats.ms * 0.9f + ms * 0.1f;
    g_stats = st;
}

bool isMember(uint64_t entity) { return g_memberOf.count(entity) > 0; }

json routine(World& world, uint64_t entity) {
    auto it = g_memberOf.find(entity);
    if (it == g_memberOf.end()) return nullptr;
    auto ait = g_areas.find(it->second.first);
    if (ait == g_areas.end() || it->second.second >= ait->second.people.size()) return nullptr;
    Area& a = ait->second;
    Person& p = a.people[it->second.second];
    if (p.entity != entity) return nullptr;
    flecs::entity area(world.ecs(), it->second.first);
    const Population* pop = area.try_get<Population>();
    if (!pop || !pop->routine) return nullptr;
    const Transform* at = area.try_get<Transform>();
    if (const Transform* t = flecs::entity(world.ecs(), entity).try_get<Transform>()) p.pos = t->pos;
    // Re-plan when a stroll point was reached or the schedule moved on.
    if (p.hasGoal && p.target < 0 && distXZ(p.pos, p.goal) < 2.f) p.hasGoal = false;
    plan(world, a, p, world.env.time, at ? at->pos : p.pos, pop->radius);
    json j = {{"activity", p.activity}, {"goal", {p.goal.x, p.goal.y, p.goal.z}}, {"inside", p.target >= 0}};
    if (p.target >= 0) j["place"] = a.places[p.target].building;
    if (p.home >= 0) j["home"] = a.places[p.home].building;
    if (p.work >= 0) j["work"] = a.places[p.work].building;
    return j;
}

std::string goInside(World& world, uint64_t entity) {
    auto it = g_memberOf.find(entity);
    if (it == g_memberOf.end()) return "is not a population member";
    Area& a = g_areas[it->second.first];
    Person& p = a.people[it->second.second];
    if (p.target < 0) return "has no building to go into now (npc:routine().inside is false)";
    if (const Transform* t = flecs::entity(world.ecs(), entity).try_get<Transform>(); t && distXZ(t->pos, p.goal) > 4.f)
        return std::format("is {:.0f} m from the door; walk there first", distXZ(t->pos, p.goal));
    p.inside = p.target;
    p.hasGoal = false;
    p.pos = p.goal;
    g_memberOf.erase(entity);
    p.entity = 0;
    g_wentInside.push_back(entity); // removed at the next update (not in the middle of its brain's step)
    return "";
}

} // namespace kairn::population
