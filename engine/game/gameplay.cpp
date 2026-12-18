#include "game/gameplay.h"

#include "combat/combat.h"

#include "input/input.h"
#include "physics/physics.h"
#include "vehicle/vehicles.h"
#include "world/world.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <vector>

namespace kairn {
namespace {

float pitchMin(CameraMode m) { return m == CameraMode::First ? -85.f : -70.f; }
float pitchMax(CameraMode m) { return m == CameraMode::First ? 85.f : 50.f; }

// What the camera follows: the vehicle when its follow target is driving one.
flecs::entity followTarget(World& world, const Camera& c) {
    flecs::entity t = world.find(c.follow);
    if (t && t.has<Driving>()) {
        flecs::entity v(world.ecs(), t.get<Driving>().vehicle);
        if (v.is_alive()) return v;
    }
    return t;
}

float wrap180(float a) {
    a = std::fmod(a + 180.f, 360.f);
    return a < 0 ? a + 180.f : a - 180.f;
}

} // namespace

bool Gameplay::followActive(World& world) const {
    if (freeCamera) return false;
    flecs::entity cam = world.activeCamera();
    return cam && !cam.get<Camera>().follow.empty() && world.find(cam.get<Camera>().follow);
}

Gameplay::Rig& Gameplay::rigFor(World& world, uint64_t camera) {
    Rig& r = rigs_[camera];
    if (!r.init) {
        flecs::entity cam(world.ecs(), camera);
        const Camera& c = cam.get<Camera>();
        flecs::entity target = world.find(c.follow);
        r.yaw = target ? eulerFromQuat(target.get<Transform>().rot).y : eulerFromQuat(cam.get<Transform>().rot).y;
        r.pitch = c.mode == CameraMode::First ? 0.f : -12.f;
        r.dist = c.distance;
        r.init = true;
    }
    return r;
}

void Gameplay::update(World& world, Input& input, Physics& physics, float dt) {
    flecs::entity cam = world.activeCamera();
    bool follow = followActive(world);
    float controlYaw = cam ? eulerFromQuat(cam.get<Transform>().rot).y : 0.f;
    uint64_t firstPersonTarget = 0;
    if (follow && !cinematic) {
        Camera c = cam.get<Camera>();
        if (input.pressed("camera")) { // toggle third/first person (live only)
            c.mode = c.mode == CameraMode::Third ? CameraMode::First : CameraMode::Third;
            cam.set<Camera>(c);
        }
        Rig& r = rigFor(world, cam.id());
        float lx = input.value("look_x"), ly = input.value("look_y");
        if (c.mode == CameraMode::First) {
            r.headYaw = std::clamp(r.headYaw - lx, -90.f, 90.f);
            r.headPitch = std::clamp(r.headPitch - ly, -38.f, 19.f);
        }
        r.yaw -= lx;
        r.pitch = std::clamp(r.pitch - ly, pitchMin(c.mode), pitchMax(c.mode));
        r.lookIdle = std::abs(lx) + std::abs(ly) > 0.01f ? 0.f : r.lookIdle + dt;
        controlYaw = r.yaw;
        if (c.mode == CameraMode::First) firstPersonTarget = world.find(c.follow).id();
    }

    // Player characters: move relative to where the camera looks.
    float yr = controlYaw * kDegToRad;
    float3 forward{-std::sin(yr), 0, -std::cos(yr)}, right{std::cos(yr), 0, -std::sin(yr)};
    float mx = input.value("move_x"), my = input.value("move_y");
    std::vector<flecs::entity> players;
    world.ecs().each([&](flecs::entity e, const Character& ch) {
        if (ch.player) players.push_back(e);
    });
    for (flecs::entity e : players) {
        if (e.has<Ragdolled>() || e.has<GettingUp>()) continue; // limp or getting up: no control
        if (cinematic) { // a cutscene: stand (its walks move the player), cars brake
            if (const Driving* d = e.try_get<Driving>()) {
                VehicleControl vc;
                vc.brake = 1;
                physics.drive(d->vehicle, vc);
            } else physics.control(e.id(), {});
            continue;
        }
        if (const Driving* d = e.try_get<Driving>()) { // driving
            if (input.pressed("interact")) {
                vehicles::exit(world, physics, e.id());
                continue;
            }
            float speed = physics.vehicle(d->vehicle).speed;
            VehicleControl vc;
            vc.steer = mx;
            if (my > 0) { // forward; brake first if rolling backward
                if (speed < -1.f) vc.brake = my;
                else vc.throttle = my;
            } else if (my < 0) { // brake; reverse once stopped
                if (speed > 1.f) vc.brake = -my;
                else vc.throttle = my;
            }
            vc.handbrake = input.down("jump");
            physics.drive(d->vehicle, vc);
            continue;
        }
        if (e.has<Dead>()) {
            physics.control(e.id(), {});
            continue;
        }
        if (input.pressed("interact") && vehicles::enter(world, physics, e.id()).empty()) continue;
        CharacterControl ctl;
        bool aiming = false;
        if (e.has<Armed>()) { // switching weapons (errors: no such slot; ignored)
            if (input.pressed("next_weapon")) combat::switchWeapon(e, "next");
            else if (input.pressed("prev_weapon")) combat::switchWeapon(e, "prev");
            else
                for (int i = 1; i <= 9; ++i)
                    if (input.pressed("weapon_" + std::to_string(i))) {
                        combat::switchWeapon(e, std::to_string(i));
                        break;
                    }
        }
        if (const Armed* a = e.try_get<Armed>(); a && cam) {
            // What the middle of the view points at: the ray starts level with the player, so nothing between the
            // camera and the player gets in the way.
            const Transform& ct = cam.get<Transform>();
            float3 fwd = ct.rot.rotate({0, 0, -1});
            float3 chest = e.get<Transform>().pos + float3{0, 1.4f, 0};
            float3 start = ct.pos + fwd * std::max(0.f, dot(chest - ct.pos, fwd));
            const combat::WeaponDef* d = combat::weapon(a->type);
            float range = d ? d->range : 150.f;
            auto hit = physics.raycast(start, fwd, range, e.id());
            float3 point = hit ? hit->pos : start + fwd * range;
            aiming = input.down("aim");
            bool trigger = d && d->automatic ? input.down("fire") : input.pressed("fire");
            if (aiming || trigger) combat::aim(e, point);
            if (trigger) {
                combat::Shot shot;
                combat::fire(world, physics, e, point, shot);
            }
            if (input.pressed("reload")) combat::reload(e);
            if (Armed* a2 = e.try_get_mut<Armed>()) {
                aiming = aiming || a2->aimHold > 0;
                if (follow && a2->camKick != 0) { // recoil: the view climbs (combat::fire adds a third of the kick)
                    rigFor(world, cam.id()).pitch += a2->camKick;
                    a2->camKick = 0;
                }
            }
        }
        const Character& ch = e.get<Character>();
        const bool followed = follow && followTarget(world, cam.get<Camera>()) == e;
        const bool shoulder = ch.shoulder && followed;
        float2 stick{mx, my};
        if (shoulder) {
            aiming = aiming || input.down("aim");
            ctl.toggleCrouch = input.pressed("crouch");
            ctl.yaw = controlYaw;
            // Normalize before applying the speed cap so diagonals stay inside the same envelope.
            float scale = 1.f / std::max(1.f, length(stick));
            stick.x *= scale * 0.91f;
            stick.y *= scale * (my < 0 ? 0.76f : 1.f);
        }
        if (followed) rigFor(world, cam.id()).aiming = aiming;
        float3 m = right * stick.x + forward * stick.y;
        if (aiming) { // aiming: walk (character.aim_speed)
            if (ch.speed > ch.aimSpeed && ch.speed > 0) m = m * (ch.aimSpeed / ch.speed);
        }
        ctl.move = {m.x, m.z};
        ctl.jump = input.pressed("jump");
        ctl.sprint = input.down("sprint") && !aiming && (!shoulder || stick.y > 0.15f);
        if (e.id() == firstPersonTarget || aiming) ctl.yaw = controlYaw;
        physics.control(e.id(), ctl);
    }
}

void Gameplay::updateCameras(World& world, Physics& physics, float dt) {
    world.hiddenInView = 0;
    // Drivers ride along with their vehicle (they are out of physics meanwhile).
    std::vector<flecs::entity> drivers;
    world.ecs().each([&](flecs::entity e, const Driving&) { drivers.push_back(e); });
    for (flecs::entity e : drivers) {
        flecs::entity v(world.ecs(), e.get<Driving>().vehicle);
        if (!v.is_alive()) { // the vehicle went away: put them back on their feet
            e.remove<Driving>();
            e.remove<Hidden>();
            continue;
        }
        Transform t = e.get<Transform>();
        t.pos = v.get<Transform>().pos;
        t.rot = quatFromEuler({0, eulerFromQuat(v.get<Transform>().rot).y, 0});
        e.set<Transform>(t);
    }
    if (!followActive(world)) return;
    flecs::entity cam = world.activeCamera();
    Camera c = cam.get<Camera>();
    flecs::entity target = followTarget(world, c);
    const Transform tt = target.get<Transform>();
    Rig& r = rigFor(world, cam.id());
    bool inVehicle = target.has<Vehicle>();
    if (inVehicle && c.mode == CameraMode::First && target.get<Vehicle>().cockpit) {
        // Sample the chassis after physics so the dashboard stays locked to the camera.
        if (r.lookIdle > 0.8f) {
            r.headYaw *= std::exp(-4.f * dt);
            r.headPitch *= std::exp(-4.f * dt);
        }
        r.yaw = eulerFromQuat(tt.rot).y;
        r.pitch = -10.f;
        Transform eye = cam.get<Transform>();
        eye.pos = tt.pos + tt.rot.rotate(*target.get<Vehicle>().cockpit);
        eye.rot = tt.rot * quatFromEuler({r.headPitch - 7.f, r.headYaw, 0});
        cam.set<Transform>(eye);
        return;
    }
    r.headYaw = r.headPitch = 0;
    if (inVehicle) { // a chase camera: further out, and swinging back behind the car when not looking around
        c.mode = CameraMode::Third;
        c.distance = c.distance * 1.3f + 2.f;
        c.height = 1.9f;
        if (r.lookIdle > 0.8f) {
            float carYaw = eulerFromQuat(tt.rot).y;
            r.yaw += wrap180(carYaw - r.yaw) * std::min(1.f, 2.5f * dt);
            r.pitch += (-10.f - r.pitch) * std::min(1.f, 2.f * dt);
        }
    }
    r.pitch = std::clamp(r.pitch, pitchMin(c.mode), pitchMax(c.mode));
    quat rot = quatFromEuler({r.pitch, r.yaw, 0});
    float3 pos;
    const Character* ch = target.try_get<Character>();
    bool shoulder = ch && ch->shoulder && ch->player;
    if (c.mode == CameraMode::First) {
        pos = tt.pos + float3{0, c.height - (shoulder && physics.character(target.id()).crouched ? 0.54f : 0.f), 0};
        world.hiddenInView = target.id();
    } else if (shoulder) {
        auto state = physics.character(target.id());
        float speed = length(float2{state.velocity.x, state.velocity.z});
        auto ease = [dt](float& value, float goal, float rate) {
            value += (goal - value) * (1.f - std::exp(-rate * dt));
        };
        ease(r.aimBlend, r.aiming ? 1.f : 0.f, 23.f);
        ease(r.lowBlend, state.crouched ? 1.f : 0.f, 18.f);
        ease(r.runBlend, std::clamp((speed - ch->speed) / std::max(0.1f, ch->sprintSpeed - ch->speed), 0.f, 1.f), 8.f);
        if (!r.trackingHeight || std::abs(r.followY - tt.pos.y) > 1.5f) r.followY = tt.pos.y;
        r.trackingHeight = true;
        // Give takeoff some lift in frame, then catch up on descent before touchdown.
        ease(r.followY, tt.pos.y, state.grounded || state.velocity.y < 0.f ? 24.f : 16.f);
        // Sweep the entire offset from the player, including the sideways reach around corners.
        float pivot = c.height - 0.43f * r.lowBlend + 0.025f * r.runBlend;
        pivot += (0.20f + 0.035f * r.lowBlend) * r.aimBlend;
        float3 base{tt.pos.x, r.followY + pivot, tt.pos.z};
        float boom = c.distance * (1.f - 0.45f * r.aimBlend) + 0.035f * r.runBlend;
        float offset = 0.34f + (0.10f + 0.055f * r.lowBlend) * r.aimBlend;
        float3 arm = rot.rotate({offset, 0, boom});
        // Under a low roof flatten the boom before retracting it, preserving the shoulder view.
        if (state.crouched) {
            float3 anchor = tt.pos + float3{0, ch->height * 0.48f, 0};
            float reach = base.y - anchor.y + std::max(0.f, arm.y) + 0.2f;
            if (auto roof = physics.raycast(anchor, {0, 1, 0}, reach, target.id())) {
                float ceiling = roof->pos.y - 0.2f;
                base.y = std::min(base.y, ceiling);
                arm.y = std::min(arm.y, ceiling - base.y);
            }
        }
        float limit = physics.cameraSweep(base, arm, 0.17f, target.id()) * boom;
        ease(r.dist, boom, 24.f);
        r.dist = std::min(r.dist, limit);
        pos = base + arm * (r.dist / boom);
        if (r.dist < 0.48f) world.hiddenInView = target.id();
    } else {
        // Aiming: over the right shoulder and closer in.
        r.aimBlend += ((r.aiming && !inVehicle ? 1.f : 0.f) - r.aimBlend) * std::min(1.f, dt * 10.f);
        float3 pivot = tt.pos + float3{0, c.height - 0.1f * r.aimBlend, 0} + rot.rotate({0.55f * r.aimBlend, 0, 0});
        float3 back = rot.rotate({0, 0, 1});
        // Pull in when something is between the pivot and the camera; ease back out.
        float want = c.distance + (std::min(c.distance, 1.6f) - c.distance) * r.aimBlend;
        if (auto hit = physics.raycast(pivot, back, c.distance + 0.3f, target.id())) want = std::max(0.4f, hit->dist - 0.3f);
        r.dist = want < r.dist ? want : r.dist + (want - r.dist) * std::min(1.f, 6.f * dt);
        pos = pivot + back * r.dist;
    }
    Transform t = cam.get<Transform>();
    t.pos = pos;
    t.rot = rot;
    cam.set<Transform>(t);
}

void Gameplay::alignRig(World& world, float yaw, float pitch) {
    if (!followActive(world)) return;
    flecs::entity cam = world.activeCamera();
    Rig& r = rigFor(world, cam.id());
    CameraMode m = cam.get<Camera>().mode;
    r.yaw = yaw;
    r.pitch = std::clamp(m == CameraMode::First ? pitch : std::min(pitch, -5.f), pitchMin(m), pitchMax(m));
    r.lookIdle = 0;
}

std::string Gameplay::cameraStatus(World& world) const {
    flecs::entity cam = world.activeCamera();
    if (!cam) return "no camera";
    if (freeCamera) return "free fly (F1 to return)";
    const Camera& c = cam.get<Camera>();
    if (c.follow.empty()) return "fixed";
    if (!world.find(c.follow)) return std::format("follow target '{}' missing", c.follow);
    return std::format("{} person on '{}'", c.mode == CameraMode::First ? "first" : "third", c.follow);
}

} // namespace kairn
