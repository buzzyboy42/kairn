// Vehicle wheels and getting in and out. Traffic is in traffic.cpp.
//
// Wheels: a vehicle model's wheel_* joints are rigidly skinned (see tools/blender/make_test_assets.py, car.glb).
// Each frame the joint matrices come from the simulation: skin = wheel transform (wheel space -> model space, from
// Jolt: suspension travel, steering, spin) x translate(-rest hub). Every other joint stays in its bind pose. They
// go in an Animator component like any animated model, so the renderer skins them (and poses them for ray tracing)
// with no special case; the animation system skips vehicles.
#include "vehicle/vehicles.h"

#include "assets/assets.h"
#include "core/log.h"
#include "physics/physics.h"
#include "world/world.h"

#include <cmath>
#include <format>

namespace kairn::vehicles {

void poseWheels(World& world, Physics& physics, Assets& assets) {
    world.ecs().each([&](flecs::entity e, const Vehicle&, const ModelRef& m) {
        if (m.path.empty()) return; // (no model yet: nothing to pose)
        const Model* model = assets.model(m.path);
        if (!model || !model->error.empty() || !model->skin) return;
        VehicleState vs = physics.vehicle(e.id(), true);
        if (!vs.exists) return;
        if (!e.has<Animator>()) e.set<Animator>(Animator{});
        Animator& an = *e.try_get_mut<Animator>();
        size_t n = model->skin->joints.size();
        bool fresh = an.modelSerial != model->serial || an.skin.size() != n;
        std::vector<float4x4> prev = std::move(an.skin);
        an.skin.assign(n, float4x4{});
        for (size_t w = 0; w < vs.wheels.size(); ++w) {
            int j = vs.wheelJoints[w];
            if (j < 0 || (size_t)j >= n) continue;
            float3 h = vs.wheelHubs[w];
            an.skin[j] = vs.wheels[w] * trs(float3{-h.x, -h.y, -h.z}, quat{}, {1, 1, 1});
        }
        // Optional instrument bones use the same bind-space pivots as the road wheels.
        for (size_t j = 0; j < n; ++j) {
            const auto& joint = model->skin->joints[j];
            float degrees;
            if (joint.name == "steering") degrees = -vs.steering * 380.f;
            else if (joint.name == "tach") degrees = -240.f * std::clamp(vs.rpm / 8000.f, 0.f, 1.f);
            else if (joint.name == "speedometer") degrees = -240.f * std::min(std::abs(vs.speed) * 3.6f / 280.f, 1.f);
            else continue;
            float3 center = matPos(inverse(joint.inverseBind));
            an.skin[j] = trs(center, axisAngle({0, 0, 1}, degrees * kDegToRad), {1,1,1}) * trs(-center, {}, {1,1,1});
        }
        an.prevSkin = fresh ? an.skin : std::move(prev);
        an.modelSerial = model->serial;
        an.skinData = model->skin;
    });
}

constexpr int kSeats = 4;

std::string enter(World& world, Physics& physics, uint64_t character, uint64_t vehicle, int seat) {
    flecs::entity ch(world.ecs(), character);
    if (!ch.is_alive() || !ch.has<Character>()) return "is not a character";
    if (ch.has<Driving>()) return "is already in a vehicle";
    if (seat >= kSeats) return std::format("has no seat {} (seats 0-{}: 0 drives)", seat, kSeats - 1);
    float3 p = ch.get<Transform>().pos;
    if (!vehicle) { // the nearest one within reach that nobody sits in
        float best = 4.5f;
        world.ecs().each([&](flecs::entity e, const Vehicle&, const Transform& t) {
            float d = length(t.pos - p);
            if (d >= best) return;
            bool taken = false;
            world.ecs().each([&](const Driving& dr) { taken |= dr.vehicle == e.id(); });
            if (!taken) best = d, vehicle = e.id();
        });
        if (!vehicle) return "no vehicle within 4.5 m";
    }
    flecs::entity v(world.ecs(), vehicle);
    if (!v.is_alive() || !v.has<Vehicle>()) return "target is not a vehicle";
    bool taken[kSeats] = {};
    world.ecs().each([&](const Driving& dr) {
        if (dr.vehicle == vehicle && dr.seat >= 0 && dr.seat < kSeats) taken[dr.seat] = true;
    });
    bool player = ch.get<Character>().player;
    if (seat < 0) { // the first free seat (the player only drives)
        for (int s = 0; s < (player ? 1 : kSeats) && seat < 0; ++s)
            if (!taken[s]) seat = s;
        if (seat < 0) return player ? "can't drive it: the driver's seat is taken" : "can't get in: the car is full";
    } else if (taken[seat]) {
        return std::format("can't sit in seat {}: it is taken", seat);
    }
    if (seat == 0) {
        releaseTraffic(vehicle);
        physics.drive(vehicle, {});
    }
    ch.set<Driving>({vehicle, seat});
    ch.add<Hidden>();
    return "";
}

std::string exit(World& world, Physics& physics, uint64_t character) {
    flecs::entity ch(world.ecs(), character);
    if (!ch.is_alive() || !ch.has<Driving>()) return "is not in a vehicle";
    uint64_t vehicle = ch.get<Driving>().vehicle;
    int seat = ch.get<Driving>().seat;
    flecs::entity v(world.ecs(), vehicle);
    Transform t = ch.get<Transform>();
    if (v.is_alive()) {
        const Transform& vt = v.get<Transform>();
        // Out of the seat's door (even seats on the left), on the ground beside the car, facing the way it faces.
        float3 left = vt.rot.rotate({-1, 0, 0}), back = vt.rot.rotate({0, 0, 1});
        left.y = 0, back.y = 0;
        left = length(left) > 0.1f ? normalize(left) : float3{-1, 0, 0};
        float side = seat % 2 == 0 ? 1.f : -1.f;
        float3 out = vt.pos + left * (1.7f * side) + back * (seat >= 2 ? 0.9f : 0.f) + float3{0, 0.3f, 0};
        if (auto hit = physics.raycast(out + float3{0, 2, 0}, {0, -1, 0}, 6.f, vehicle)) out.y = hit->pos.y + 0.05f;
        t.pos = out;
        float yaw = eulerFromQuat(vt.rot).y;
        t.rot = quatFromEuler({0, yaw, 0});
        if (seat == 0) {
            stopPursuit(vehicle);
            physics.drive(vehicle, {0, 0, 1, true}); // parked: brakes on
        }
    }
    ch.remove<Driving>();
    ch.remove<Hidden>();
    ch.set<Transform>(t);
    return "";
}

} // namespace kairn::vehicles
