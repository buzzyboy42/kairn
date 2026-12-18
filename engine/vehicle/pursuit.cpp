// Pursuit drivers (vehicle.pursue): AI cars chasing an entity.
//
// Far away (or with a building in the way) the car follows a route along the road lanes (traffic.cpp's lane graph,
// re-planned every 1.5 s or when the target has moved off the route's end); within 45 m, in plain view, it drives at
// the target:
// at where it will be (its velocity times the time to get there) for "ram", a point ahead of it for "block", or
// 12 m behind it, matching its speed, for "follow". Three rays ahead steer it around what isn't the target (buildings,
// parked cars, traffic); stuck against something, it backs out on the opposite lock (stuck again soon after: further,
// then keeps to the road for 5 s). Moving away from it, a handbrake turn; slow, a three-point turn. Like traffic, it only sets
// throttle, steering and brake: the simulation does the rest. Each car says what it is doing (vehicle.state().ai).
#include "vehicle/vehicles.h"

#include "physics/physics.h"
#include "world/world.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <unordered_map>

namespace kairn::vehicles {
namespace {

constexpr float kWheelbase = 2.64f, kMaxSteerDeg = 35.f;
constexpr float kDirect = 45.f; // m: drive straight at the target within this

struct Chase {
    uint64_t target = 0;
    PursuitOptions opt;
    std::vector<float2> route;
    size_t idx = 0;
    float replan = 0;
    float2 routeGoal;
    float stuckFor = 0, reverseFor = 0, reverseSteer = 0;
    float sinceStuck = 99, roadFor = 0; // escalation: stuck twice in 10 s -> back out further, then keep to the road
    int turnStage = 0;   // three-point turn: 1 forward on full lock, 2 back on the other lock
    float turnTime = 0, turnSide = 1;
    std::string reason;
};
std::unordered_map<uint64_t, Chase> g_chases;

float2 xz(float3 v) { return {v.x, v.z}; }
float len(float2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }
float2 norm(float2 v) {
    float l = len(v);
    return l > 1e-6f ? v * (1.f / l) : float2{0, -1};
}
float dot2(float2 a, float2 b) { return a.x * b.x + a.y * b.y; }

// What the target is in: its vehicle when it is in one.
flecs::entity body(World& world, uint64_t target) {
    flecs::entity t(world.ecs(), target);
    if (!t.is_alive()) return {};
    if (const Driving* d = t.try_get<Driving>()) {
        flecs::entity v(world.ecs(), d->vehicle);
        if (v.is_alive()) return v;
    }
    return t;
}

bool hasDriver(World& world, uint64_t vehicle) {
    bool yes = false;
    world.ecs().each([&](const Driving& d) { yes |= d.vehicle == vehicle && d.seat == 0; });
    return yes;
}

std::string nameOf(flecs::entity e) { return e.name() ? std::string(e.name().c_str()) : std::to_string(e.id()); }

void chase(World& world, Physics& physics, uint64_t id, Chase& c, float dt) {
    flecs::entity car(world.ecs(), id);
    flecs::entity tgt = body(world, c.target);
    if (!tgt || !tgt.has<Transform>()) {
        c.reason = "lost its target";
        physics.drive(id, {0, 0, 1, false});
        return;
    }
    if (!hasDriver(world, id)) {
        c.reason = "no driver";
        return;
    }
    const Transform& t = car.get<Transform>();
    float2 pos = xz(t.pos), fwd = norm(xz(t.rot.rotate({0, 0, -1}))), right{-fwd.y, fwd.x};
    VehicleState vs = physics.vehicle(id);
    float speed = vs.speed;
    const Transform& tt = tgt.get<Transform>();
    float2 tpos = xz(tt.pos);
    float2 tvel{0, 0};
    if (tgt.has<Vehicle>()) tvel = xz(physics.vehicle(tgt.id()).velocity);
    else if (auto v = physics.velocity(tgt.id())) tvel = xz(*v);
    float2 tfwd = len(tvel) > 2.f ? norm(tvel) : norm(xz(tt.rot.rotate({0, 0, -1})));
    float dist = len(tpos - pos);
    std::string who = nameOf(flecs::entity(world.ecs(), c.target));

    c.sinceStuck += dt;
    c.roadFor -= dt;
    VehicleControl ctl;
    if (c.reverseFor > 0) { // backing out after getting stuck
        c.reverseFor -= dt;
        ctl.throttle = speed > 0.5f ? 0.f : -0.7f;
        ctl.brake = speed > 0.5f ? 1.f : 0.f;
        ctl.steer = c.reverseSteer;
        c.reason = "stuck: backing out";
        physics.drive(id, ctl);
        return;
    }

    // Where to go.
    float2 aim;
    bool direct = dist < kDirect && c.roadFor <= 0;
    if (direct) { // only in plain view: a building between them means going round by road
        float3 eye = t.pos + float3{0, 1.f, 0};
        float3 to = tt.pos + float3{0, 1.f, 0} - eye;
        float d = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
        if (d > 0.1f) {
            auto hit = physics.raycast(eye, to * (1.f / d), d, id);
            if (hit && hit->entity != tgt.id() && hit->entity != c.target) {
                flecs::entity h(world.ecs(), hit->entity);
                bool soft = h.is_alive() && (h.has<Character>() || h.has<Vehicle>()); // people, traffic: still in view
                if (!soft) direct = false;
            }
        }
    }
    std::string how;
    if (direct) {
        float lead = std::clamp(dist / std::max(8.f, std::abs(speed)), 0.f, 1.5f);
        bool behindIt = dot2(pos - tpos, tfwd) < 0; // we're behind the target (it's driving away from us)
        if (c.opt.style == "block" && behindIt) {
            aim = tpos + tvel * lead + tfwd * 7.f;
            how = "cutting in front of";
        } else if (c.opt.style == "block") {
            aim = tpos + tvel * lead; // it's coming at us: block its way
            how = "blocking";
        } else if (c.opt.style == "follow") {
            aim = tpos - tfwd * 12.f;
            how = "following";
        } else {
            aim = tpos + tvel * lead;
            how = "ramming";
        }
    } else {
        c.replan -= dt;
        if (c.route.empty() || c.replan <= 0 || len(c.routeGoal - tpos) > 15.f) {
            c.replan = 1.5f;
            c.routeGoal = tpos;
            c.idx = 0;
            if (!roadRoute(pos, fwd, tpos, c.route)) c.route.clear();
        }
        if (c.route.empty()) {
            aim = tpos;
            how = "driving at";
        } else {
            size_t best = c.idx;
            float bd = 1e9f;
            for (size_t i = c.idx; i < std::min(c.route.size(), c.idx + 20); ++i)
                if (float d = len(c.route[i] - pos); d < bd) bd = d, best = i;
            c.idx = best;
            float look = std::clamp(std::abs(speed) * 0.9f, 6.f, 20.f), acc = 0;
            aim = c.route.back();
            for (size_t i = c.idx; i + 1 < c.route.size(); ++i) {
                acc += len(c.route[i + 1] - c.route[i]);
                if (acc >= look) {
                    aim = c.route[i + 1];
                    break;
                }
            }
            how = "chasing";
        }
    }

    // Pure pursuit toward the aim point.
    float2 rel = aim - pos;
    float lx = dot2(rel, right), lz = dot2(rel, fwd);
    float steer;
    if (lz < 0.5f) steer = lx >= 0 ? 1.f : -1.f; // behind: full lock toward it
    else steer = std::clamp(std::atan2(2.f * kWheelbase * lx, lx * lx + lz * lz) / (kMaxSteerDeg * 0.0174533f), -1.f, 1.f);

    // Avoid what isn't the target: three rays at bumper height from the left corner, the middle and the right corner
    // of the nose, along the way it is steering (the car's own width, so walls beside the road don't count).
    float reach = 6.f + std::abs(speed) * 1.1f;
    float3 nose = t.pos + t.rot.rotate({0, 0.7f, -2.3f});
    float blocked[3] = {1e9f, 1e9f, 1e9f};
    std::string around;
    float2 along = norm(fwd + right * (std::clamp(steer, -1.f, 1.f) * 0.35f));
    for (int i = 0; i < 3; ++i) {
        float3 from = nose + t.rot.rotate({(i - 1) * 0.85f, 0, 0});
        float2 d2 = along;
        auto hit = physics.raycast(from, {d2.x, 0, d2.y}, reach, id);
        if (!hit) continue;
        flecs::entity h(world.ecs(), hit->entity);
        if (hit->entity == tgt.id() || hit->entity == c.target) continue; // that's what we want to hit
        if (h.is_alive() && h.has<Character>() && !h.has<Vehicle>()) continue; // people: brake below, don't swerve
        if (hit->normal.y > 0.7f) continue; // the road rising, not a wall
        blocked[i] = hit->dist;
        if (around.empty())
            around = !hit->entity ? "the ground" : h.is_alive() && h.name() ? h.name().c_str() : "something";
    }
    float nearest = std::min({blocked[0], blocked[1], blocked[2]});
    if (nearest < reach) {
        float side = blocked[0] > blocked[2] ? -1.f : 1.f; // toward the freer side
        steer = std::clamp(steer + side * (0.25f + 0.75f * (1.f - nearest / reach)), -1.f, 1.f);
        if (how != "ramming") how = "swerving around " + around + " to chase";
    }

    // Speed: flat out, slower into turns, braking before something in the way; following matches the target.
    float want = c.opt.speed * (1.f - 0.55f * std::min(1.f, std::abs(steer)));
    if (c.opt.style == "follow" && direct) want = std::min(want, len(tvel) + (dist - 12.f) * 0.5f);
    if (nearest < reach) want = std::min(want, std::max(3.f, nearest - 4.f));
    if (!direct && dist < 70.f) want = std::min(want, std::max(12.f, dist * 0.4f));
    // The way on is behind and we're moving: a handbrake turn (full lock, rear wheels locked) until it's in front.
    if (lz < 0 && speed > 6.f && speed < 20.f && !c.turnStage) {
        VehicleControl hc;
        hc.steer = lx >= 0 ? 1.f : -1.f;
        hc.handbrake = true;
        hc.throttle = 0.3f;
        physics.drive(id, hc);
        c.stuckFor = 0;
        c.reason = std::format("handbrake turn to chase {} ({:.0f} m)", who, dist);
        return;
    }
    // The way on is behind and we're slow: a three-point turn (forward on full lock toward it until something is
    // close ahead, back on the other lock until something is close behind, until it is in front).
    if (!c.turnStage && lz < 0 && std::abs(speed) < 6.f) {
        c.turnStage = 1, c.turnTime = 0;
        c.turnSide = lx >= 0 ? 1.f : -1.f;
    }
    if (c.turnStage) {
        if (lz > 0 && std::abs(lx) < lz * 1.2f) {
            c.turnStage = 0; // facing it (within 50 degrees): drive on
        } else {
            c.turnTime += dt;
            auto ray = [&](float3 from, float2 d2, float reachM) {
                auto hit = physics.raycast(from, {d2.x, 0, d2.y}, reachM, id);
                if (!hit || hit->entity == tgt.id() || hit->normal.y > 0.7f) return reachM;
                return hit->dist;
            };
            bool still = c.turnTime > 1.f && std::abs(speed) < 0.3f;
            VehicleControl tc;
            if (c.turnStage == 1) {
                float2 side = fwd * 0.7f + right * (0.7f * c.turnSide);
                if (ray(nose, fwd, 4.f) < 3.5f || ray(nose, side, 4.f) < 3.f || c.turnTime > 3.f || still)
                    c.turnStage = 2, c.turnTime = 0;
                tc.steer = c.turnSide;
                if (speed < -0.3f) tc.brake = 1;
                else tc.throttle = speed < 4.f ? 0.45f : 0.f;
            } else {
                float3 tail = t.pos + t.rot.rotate({0, 0.7f, 2.3f});
                if (ray(tail, fwd * -1.f, 3.f) < 2.5f || c.turnTime > 2.5f || still) c.turnStage = 1, c.turnTime = 0;
                tc.steer = -c.turnSide;
                if (speed > 0.3f) tc.brake = 1;
                else tc.throttle = -0.5f;
            }
            physics.drive(id, tc);
            c.stuckFor = 0;
            c.reason = std::format("turning around to chase {} ({:.0f} m)", who, dist);
            return;
        }
    }
    if (speed < want - 0.5f) ctl.throttle = std::clamp((want - speed) * 0.25f, 0.3f, 1.f);
    else if (speed > want + 1.5f) ctl.brake = std::clamp((speed - want) * 0.15f, 0.1f, 1.f);
    ctl.steer = steer;
    physics.drive(id, ctl);

    // Stuck: no progress while trying to go.
    c.stuckFor = (want > 2.5f && std::abs(speed) < 1.f) ? c.stuckFor + dt : 0.f;
    if (c.stuckFor > 1.5f) {
        bool again = c.sinceStuck < 10.f;
        c.stuckFor = 0;
        c.sinceStuck = 0;
        c.reverseFor = again ? 2.6f : 1.4f;
        c.reverseSteer = steer >= 0 ? -1.f : 1.f;
        if (again) c.roadFor = 5.f, c.route.clear();
    }
    c.reason = std::format("{} {} ({:.0f} m{})", how, who, dist, direct || c.route.empty() ? "" : ", by road");
}

} // namespace

std::string pursue(World& world, uint64_t vehicle, uint64_t target, const PursuitOptions& o) {
    flecs::entity v(world.ecs(), vehicle);
    if (!v.is_alive() || !v.has<Vehicle>()) return "is not a vehicle";
    flecs::entity t(world.ecs(), target);
    if (!t.is_alive() || !t.has<Transform>()) return "has no target to chase";
    if (o.style != "ram" && o.style != "block" && o.style != "follow")
        return "style must be \"ram\", \"block\" or \"follow\", got \"" + o.style + "\"";
    releaseTraffic(vehicle);
    Chase& c = g_chases[vehicle];
    c = Chase{};
    c.target = target;
    c.opt = o;
    return "";
}

void stopPursuit(uint64_t vehicle) { g_chases.erase(vehicle); }
bool isPursuing(uint64_t vehicle) { return g_chases.count(vehicle) > 0; }
uint32_t pursuitCount() { return (uint32_t)g_chases.size(); }

std::string pursuitState(uint64_t vehicle) {
    auto it = g_chases.find(vehicle);
    return it == g_chases.end() ? std::string() : it->second.reason;
}

void updatePursuits(World& world, Physics& physics, float dt) {
    for (auto it = g_chases.begin(); it != g_chases.end();) {
        flecs::entity v(world.ecs(), it->first);
        if (!v.is_alive() || !v.has<Vehicle>()) {
            it = g_chases.erase(it);
            continue;
        }
        chase(world, physics, it->first, it->second, dt);
        ++it;
    }
}

} // namespace kairn::vehicles
