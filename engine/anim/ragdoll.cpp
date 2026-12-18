// Ragdolls: body plans from skeletons and meshes, starting and stopping, posing skeletons from physics, getting up.
// See ragdoll.h and docs/ragdoll.md. Jolt stays in physics.cpp: this file builds a RagdollPlan and reads poses back.
#include "anim/ragdoll.h"

#include "anim/animation.h"
#include "water/water.h"
#include "assets/model.h"
#include "core/log.h"
#include "physics/physics.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <unordered_map>

namespace kairn::ragdoll {
namespace {

// ---------- small math ----------

float4x4 rigid(float3 p, quat r) { return trs(p, r, {1, 1, 1}); }

// T, R, S of an affine matrix (no shear assumed).
void decompose(const float4x4& m, float3& t, quat& r, float3& s) {
    t = matPos(m);
    s = {length(matCol(m, 0)), length(matCol(m, 1)), length(matCol(m, 2))};
    r = matRot(m);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}
bool has(const std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words)
        if (s.find(w) != std::string::npos) return true;
    return false;
}

// ---------- plans ----------

struct Plan {
    std::shared_ptr<const SkinData> skin; // kept alive: the cache is keyed by its address
    std::shared_ptr<RagdollPlan> physics;
    std::vector<int> partJoint;           // per part
    std::vector<int> jointPart;           // per joint: its part, or -1 (follows its parent)
    std::vector<bool> leg;                // per part: thigh, shin or foot (they brace hardest in a stagger)
    std::vector<bool> foot;               // per part: what it stands on (the lowest part of each leg)
    int chest = 0;                        // the highest torso part (which way it faces: lying on back or front)
    float3 forward{0, 0, -1};             // which way the model faces (model space)
};

std::map<std::string, std::shared_ptr<Plan>> g_plans;

enum class Kind { Knee, Elbow, Thigh, UpperArm, Shoulder, Neck, Head, Spine, Hand, Foot, Other };
Kind classify(const std::string& jointName) {
    std::string n = lower(jointName);
    if (has(n, {"shin", "calf", "knee", "lowerleg", "lower_leg", "leg_lower", "leglower"})) return Kind::Knee;
    if (has(n, {"forearm", "lowerarm", "lower_arm", "arm_lower", "elbow"})) return Kind::Elbow;
    if (has(n, {"thigh", "upleg", "upperleg", "upper_leg", "leg_upper"})) return Kind::Thigh;
    if (has(n, {"foot", "ankle", "toe"})) return Kind::Foot;
    if (has(n, {"hand", "wrist", "palm"})) return Kind::Hand;
    if (has(n, {"clavicle", "shoulder", "collar"})) return Kind::Shoulder;
    if (has(n, {"upperarm", "upper_arm", "arm"})) return Kind::UpperArm;
    if (has(n, {"leg"})) return Kind::Knee; // "LeftLeg" next to "LeftUpLeg"
    if (has(n, {"neck"})) return Kind::Neck;
    if (has(n, {"head", "skull"})) return Kind::Head;
    if (has(n, {"spine", "chest", "torso", "abdomen", "pelvis", "back", "waist", "belly"})) return Kind::Spine;
    return Kind::Other;
}

struct Capsule {
    float3 a, b;
    float r = 0.05f;
    float extent = 0; // along the main axis, before the radius is taken off
};

// Capsule around points (in the frame they are given in): the main axis by PCA, robust ends and radius.
Capsule fitCapsule(const std::vector<float3>& pts) {
    Capsule c;
    if (pts.size() < 4) return c;
    float3 mean;
    for (float3 p : pts) mean += p;
    mean = mean * (1.f / pts.size());
    float xx = 0, xy = 0, xz = 0, yy = 0, yz = 0, zz = 0;
    for (float3 p : pts) {
        float3 d = p - mean;
        xx += d.x * d.x, xy += d.x * d.y, xz += d.x * d.z, yy += d.y * d.y, yz += d.y * d.z, zz += d.z * d.z;
    }
    float3 axis = normalize(float3{1, 1.3f, 0.7f});
    for (int i = 0; i < 24; ++i) { // power iteration: the direction the points spread along most
        float3 n{xx * axis.x + xy * axis.y + xz * axis.z, xy * axis.x + yy * axis.y + yz * axis.z,
                 xz * axis.x + yz * axis.y + zz * axis.z};
        if (length(n) < 1e-12f) break;
        axis = normalize(n);
    }
    std::vector<float> along, across;
    along.reserve(pts.size()), across.reserve(pts.size());
    for (float3 p : pts) {
        float3 d = p - mean;
        float t = dot(d, axis);
        along.push_back(t);
        across.push_back(length(d - axis * t));
    }
    auto pct = [](std::vector<float>& v, float f) {
        size_t k = std::min(v.size() - 1, (size_t)(f * (v.size() - 1)));
        std::nth_element(v.begin(), v.begin() + k, v.end());
        return v[k];
    };
    float t0 = pct(along, 0.02f), t1 = pct(along, 0.98f);
    float r = pct(across, 0.65f);
    c.extent = t1 - t0;
    r = std::clamp(r, 0.025f, std::max(0.025f, 0.5f * c.extent));
    float m0 = t0 + r, m1 = t1 - r;
    if (m1 < m0) m0 = m1 = (t0 + t1) * 0.5f;
    c.a = mean + axis * m0;
    c.b = mean + axis * m1;
    c.r = r;
    return c;
}

std::shared_ptr<Plan> buildPlan(const std::shared_ptr<const SkinData>& sk, float3 scale, const RagdollDesc& d,
                                std::string& err) {
    const size_t n = sk->joints.size();
    float4x4 S = trs({}, {}, scale);
    std::vector<float4x4> rest(n); // joints at rest, model space with the entity's scale
    for (size_t j = 0; j < n; ++j) rest[j] = S * inverse(sk->joints[j].inverseBind);
    auto points = [&](size_t j) {
        std::vector<float3> out;
        if (j < sk->bonePoints.size())
            for (float3 p : sk->bonePoints[j]) out.push_back(p * scale);
        return out;
    };

    // Which joints get a body.
    std::vector<bool> sim(n, false);
    if (!d.bones.empty()) {
        for (const std::string& b : d.bones) {
            size_t j = 0;
            while (j < n && sk->joints[j].name != b) ++j;
            if (j == n) {
                std::string names;
                for (auto& J : sk->joints) names += (names.empty() ? "" : ", ") + J.name;
                err = std::format("ragdoll.bones: no joint '{}' (joints: {})", b, names);
                return nullptr;
            }
            sim[j] = true;
        }
    } else {
        for (size_t j = 0; j < n; ++j) {
            std::vector<float3> pts = points(j);
            if (pts.size() < 8) continue;
            sim[j] = fitCapsule(pts).extent >= 0.06f; // fingers, toes and twist helpers ride along
        }
    }
    auto simAncestor = [&](int j) {
        for (int p = sk->joints[j].parent; p >= 0; p = sk->joints[p].parent)
            if (sim[p]) return p;
        return -1;
    };
    // One root: the top-level simulated joint with the most simulated joints under it.
    std::vector<int> under(n, 0);
    for (size_t j = 0; j < n; ++j)
        if (sim[j])
            for (int p = simAncestor((int)j); p >= 0; p = simAncestor(p)) under[p]++;
    int root = -1;
    for (size_t j = 0; j < n; ++j)
        if (sim[j] && simAncestor((int)j) < 0 && (root < 0 || under[j] > under[root])) root = (int)j;
    if (root < 0) {
        err = "no joint carries enough of the mesh to get a body (hint: list them in ragdoll.bones)";
        return nullptr;
    }
    // Other top-level joints (a second tree beside the pelvis) ride along with the root's mesh instead: the root
    // must be the first part and every other part must hang below it. Parents come first, so one pass does it.
    for (size_t j = 0; j < n; ++j)
        if (sim[j] && (int)j != root && simAncestor((int)j) < 0) sim[j] = false;

    auto plan = std::make_shared<Plan>();
    plan->skin = sk;
    plan->physics = std::make_shared<RagdollPlan>();
    plan->jointPart.assign(n, -1);
    for (size_t j = 0; j < n; ++j) // parents come before children in the skeleton, so parts do too
        if (sim[j]) {
            plan->jointPart[j] = (int)plan->partJoint.size();
            plan->partJoint.push_back((int)j);
        }
    // The mesh each part carries: its own vertices and those of joints that follow it.
    std::vector<std::vector<float3>> carried(plan->partJoint.size());
    for (size_t j = 0; j < n; ++j) {
        int owner = sim[j] ? (int)j : simAncestor((int)j);
        if (owner < 0) owner = root;
        std::vector<float3> pts = points(j);
        auto& dst = carried[plan->jointPart[owner]];
        dst.insert(dst.end(), pts.begin(), pts.end());
    }

    // Which way the model faces: its feet point forward; else the engine's convention (-Z).
    float3 feet;
    for (size_t i = 0; i < plan->partJoint.size(); ++i) {
        int j = plan->partJoint[i];
        if (classify(sk->joints[j].name) != Kind::Foot || carried[i].size() < 4) continue;
        float3 origin = matPos(rest[j]), far = origin;
        for (float3 p : carried[i])
            if (length(p - origin) > length(far - origin)) far = p;
        feet += float3{far.x - origin.x, 0, far.z - origin.z};
    }
    if (length(feet) > 0.02f) plan->forward = normalize(feet);
    const float3 F = plan->forward;

    float totalVolume = 0;
    auto& parts = plan->physics->parts;
    parts.resize(plan->partJoint.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        int j = plan->partJoint[i];
        RagdollPart& p = parts[i];
        p.joint = sk->joints[j].name;
        int pa = simAncestor(j);
        if (pa < 0 && j != root) pa = root;
        p.parent = pa < 0 ? -1 : plan->jointPart[pa];
        p.rest = {matPos(rest[j]), matRot(rest[j])};
        quat inv = conj(p.rest.rot);
        std::vector<float3> local;
        local.reserve(carried[i].size());
        for (float3 q : carried[i]) local.push_back(inv.rotate(q - p.rest.pos));
        Capsule c = fitCapsule(local);
        if (local.size() < 4) { // a listed joint without mesh: a small capsule toward its child
            float3 to{0, 0.1f, 0};
            for (size_t k = 0; k < n; ++k)
                if (sk->joints[k].parent == j) {
                    to = inv.rotate(matPos(rest[k]) - p.rest.pos);
                    break;
                }
            c = {to * 0.1f, to * 0.9f, std::max(0.03f, length(to) * 0.15f)};
        }
        p.a = c.a, p.b = c.b, p.radius = c.r;
        float len = length(p.b - p.a);
        float vol = 3.14159f * p.radius * p.radius * (len + 4.f / 3.f * p.radius);
        p.mass = vol;
        totalVolume += vol;

        // The bone's direction: from the joint toward the far end of its capsule.
        float3 ea = p.rest.rot.rotate(p.a), eb = p.rest.rot.rotate(p.b);
        float3 far = length(eb) > length(ea) ? eb : ea;
        if (length(far) < 0.02f) far = float3{0, 0, 0} + p.rest.rot.rotate(float3{0, 1, 0});
        float3 dir = normalize(far);
        Kind k = classify(p.joint);
        auto deg = [](float v) { return v * 3.14159265f / 180.f; };
        bool hinged = false;
        if (k == Kind::Knee || k == Kind::Elbow) {
            // Positive bend swings the tip backward (knee) or forward (elbow): axis = dir x that way.
            float3 axis = cross(dir, k == Kind::Knee ? -F : F);
            if (length(axis) > 0.5f) {
                p.hinge = hinged = true;
                p.axis = normalize(axis);
                p.normal = dir;
                p.bendMin = -deg(3);
                p.bendMax = deg(k == Kind::Knee ? 140 : 145);
            }
        }
        if (!hinged) {
            p.axis = dir;
            float3 side = cross(dir, F);
            if (length(side) < 0.3f) side = cross(dir, float3{1, 0, 0});
            p.normal = normalize(side);
            float swing = 30, twist = 20;
            switch (k) {
            case Kind::Thigh: swing = 65, twist = 20; break;
            case Kind::UpperArm: swing = 80, twist = 45; break;
            case Kind::Shoulder: swing = 15, twist = 10; break;
            case Kind::Neck: swing = 30, twist = 30; break;
            case Kind::Head: swing = 40, twist = 45; break;
            case Kind::Spine: swing = 25, twist = 15; break;
            case Kind::Hand: case Kind::Foot: swing = 35, twist = 15; break;
            case Kind::Knee: case Kind::Elbow: swing = 60, twist = 10; break;
            default: break;
            }
            p.swing = deg(swing);
            p.twistMin = -deg(twist);
            p.twistMax = deg(twist);
        }
    }
    for (RagdollPart& p : parts) p.mass = std::max(0.3f, d.mass * p.mass / std::max(totalVolume, 1e-6f));
    plan->leg.assign(parts.size(), false);
    plan->foot.assign(parts.size(), false);
    std::vector<bool> hasChild(parts.size(), false);
    for (auto& p : parts)
        if (p.parent >= 0) hasChild[p.parent] = true;
    for (size_t i = 0; i < parts.size(); ++i) {
        Kind k = classify(parts[i].joint);
        plan->leg[i] = k == Kind::Thigh || k == Kind::Knee || k == Kind::Foot;
        plan->foot[i] = plan->leg[i] && !hasChild[i];
        parts[i].torso = i == 0 || k == Kind::Spine;
        if (k == Kind::Spine) plan->chest = (int)i;
    }
    return plan;
}

std::shared_ptr<Plan> planFor(const std::shared_ptr<const SkinData>& sk, float3 scale, const RagdollDesc& d,
                              std::string& err) {
    std::string bones;
    for (auto& b : d.bones) bones += b + ",";
    std::string key = std::format("{}|{:.4f},{:.4f},{:.4f}|{}|{}", (const void*)sk.get(), scale.x, scale.y, scale.z,
                                  d.mass, bones);
    if (auto it = g_plans.find(key); it != g_plans.end()) return it->second;
    auto plan = buildPlan(sk, scale, d, err);
    if (plan) g_plans[key] = plan;
    return plan;
}

// ---------- live ragdolls ----------

// Muscle tone over time, the way GTA's Euphoria ragdolls behave: a body that has just been hit or is falling is tense,
// moves as one heavy piece and reaches out to protect itself (the model's "brace" clip, if it has one); it loses
// tone over about a second and ends up slack on the ground. A light hit gives a stagger first: legs braced, the
// trunk pulled upright; if it is still standing when that ends it catches itself instead of falling.
constexpr float kLimpTone = 0.06f;    // lying: a little resistance, so limbs settle instead of flopping
constexpr float kToneFade = 0.45f;    // s: how fast a tense body goes slack
constexpr float kStaggerTime = 0.9f;  // s of trying to stay up

struct Active {
    std::shared_ptr<Plan> plan;
    std::vector<float4x4> fix;      // per part: body frame -> joint matrix (the scale the bodies leave out)
    std::vector<float3> lt, ls;     // frozen local pose of every joint (joints without a body keep it)
    std::vector<quat> lr;
    std::vector<quat> target;       // per part: the rotation (model space) its muscles aim for
    float hipHeight = 0;            // the root part above the entity's origin when it started
    float time = 0, still = 0, speed = 0, muscle = 0.7f, tone = 0;
    bool stagger = false, dead = false;
    std::string cause;
};

struct Rising { // playing a get-up clip
    float elapsed = 0, limit = 4;
    std::string cause;
};

std::unordered_map<uint64_t, Active> g_active;
std::unordered_map<uint64_t, Rising> g_rising;
std::vector<Event> g_events;
Stats g_stats;
float g_dt = 1.f / 60.f;

std::string nameOf(flecs::entity e) { return e && e.name() ? std::string(e.name().c_str()) : std::string("(unnamed)"); }

RagdollDesc descOf(flecs::entity e) {
    const RagdollDesc* d = e.try_get<RagdollDesc>();
    return d ? *d : RagdollDesc{};
}

// The skeleton from the bodies: model-space joint matrices relative to entity transform E.
void jointsFromBodies(const Active& a, const SkinData& sk, const std::vector<BodyPose>& pose, const float4x4& E,
                      std::vector<float4x4>& global) {
    float4x4 Einv = inverse(E);
    size_t n = sk.joints.size();
    global.resize(n);
    for (size_t j = 0; j < n; ++j) {
        int part = a.plan->jointPart[j];
        if (part >= 0 && part < (int)pose.size()) {
            global[j] = Einv * rigid(pose[part].pos, pose[part].rot) * a.fix[part];
        } else {
            const Joint& J = sk.joints[j];
            float4x4 local = trs(a.lt[j], a.lr[j], a.ls[j]);
            global[j] = (J.parent >= 0 ? global[J.parent] : J.base) * local;
        }
    }
}

// Ends a get-up clip early (hit again, reset): back to the animation prop.
void endRising(flecs::entity e) {
    g_rising.erase(e.id());
    if (!e.is_alive()) return;
    if (Animator* an = e.try_get_mut<Animator>()) an->override.reset();
    e.remove<GettingUp>(); // last: it moves the entity to another table
}

float groundBelow(Physics& physics, float3 p, uint64_t ignore, float fallback) {
    if (auto hit = physics.raycast(p + float3{0, 1.5f, 0}, {0, -1, 0}, 8.f, ignore, /*staticOnly=*/true)) return hit->pos.y;
    return fallback;
}

} // namespace

const Stats& stats() { return g_stats; }

std::vector<Event> takeEvents() {
    std::vector<Event> out;
    out.swap(g_events);
    return out;
}

std::string start(World& world, Physics& physics, flecs::entity e, const StartOptions& opts) {
    if (!e || !e.is_alive()) return "no such entity";
    if (e.has<Ragdolled>()) return "";
    if (e.has<Driving>()) return "is in a vehicle (vehicles::exit first)";
    if (e.has<GettingUp>()) endRising(e); // knocked down again while getting up
    const Animator* an = e.try_get<Animator>();
    const Transform* t = e.try_get<Transform>();
    if (!an || !an->skinData || !t) return "needs an animated model with a skeleton (the animation prop)";
    const SkinData& sk = *an->skinData;
    size_t n = sk.joints.size();
    if (an->skin.size() != n) return "isn't posed yet (try again next frame)";
    RagdollDesc d = descOf(e);
    if (!d.enabled) return "has \"ragdoll\": false";
    std::string err;
    auto plan = planFor(an->skinData, t->scale, d, err);
    if (!plan) return err;

    Active a;
    a.plan = plan;
    a.cause = opts.cause;
    a.muscle = d.muscle;
    a.stagger = opts.stagger && d.muscle > 0 && !opts.dead;
    a.dead = opts.dead;
    // The pose to start from: the joints where the animation has them now.
    float4x4 E = trs(t->pos, t->rot, t->scale);
    size_t parts = plan->partJoint.size();
    std::vector<BodyPose> pose(parts);
    std::vector<float3> vel(parts);
    a.fix.resize(parts);
    a.target.resize(parts);
    // What the muscles reach for: braced (arms out) when falling; the pose it stands in when staggering.
    std::vector<float4x4> brace;
    bool braced = !a.stagger && animation::sampleGlobalPose(sk, "brace", 0, brace);
    float3 base{0, 0, 0};
    if (auto cs = physics.character(e.id()); cs.exists) base = cs.velocity;
    base = base + opts.velocity;
    for (size_t i = 0; i < parts; ++i) {
        int j = plan->partJoint[i];
        float4x4 bind = inverse(sk.joints[j].inverseBind);
        float4x4 G = an->skin[j] * bind;
        float4x4 W = E * G;
        pose[i] = {matPos(W), matRot(W)};
        a.fix[i] = inverse(rigid(pose[i].pos, pose[i].rot)) * W;
        a.target[i] = matRot(braced ? brace[j] : G);
        vel[i] = base;
        if (length(opts.struck) > 0) {
            float h = pose[i].pos.y - t->pos.y; // height above the feet
            // Legs at about the striker's speed (ahead of the bumper, not under it), the trunk much slower: the
            // body wraps onto the bonnet instead of being fired off it like a ball.
            float sweep = a.stagger ? 0.45f : h < 1.f ? 1.f : h < 1.35f ? 0.75f : 0.5f;
            vel[i] = vel[i] + float3{opts.struck.x, 0, opts.struck.z} * sweep;
        }
        if (an->prevSkin.size() == n && g_dt > 0) { // limbs keep the swing the animation gave them
            float3 prev = matPos(E * an->prevSkin[j] * bind);
            float3 v = (pose[i].pos - prev) * (1.f / g_dt);
            if (length(v) > 6.f) v = normalize(v) * 6.f;
            vel[i] = vel[i] + v;
        }
    }
    a.lt = an->lastT, a.lr = an->lastR, a.ls = an->lastS;
    if (a.lt.size() != n || a.lr.size() != n || a.ls.size() != n) {
        a.lt.resize(n), a.lr.resize(n), a.ls.resize(n);
        for (size_t j = 0; j < n; ++j) a.lt[j] = sk.joints[j].t, a.lr[j] = sk.joints[j].r, a.ls[j] = sk.joints[j].s;
    }
    a.hipHeight = pose[0].pos.y - t->pos.y;
    if (std::string perr = physics.startRagdoll(e.id(), plan->physics, pose, vel); !perr.empty()) return perr;
    if (length(opts.impulse) > 0) {
        int part = -1;
        if (!opts.part.empty()) {
            for (size_t i = 0; i < parts; ++i)
                if (plan->physics->parts[i].joint == opts.part) part = (int)i;
            if (part < 0) {
                physics.stopRagdoll(e.id());
                std::string names;
                for (auto& p : plan->physics->parts) names += (names.empty() ? "" : ", ") + p.joint;
                return std::format("no ragdoll part '{}' (parts: {})", opts.part, names);
            }
        }
        physics.ragdollImpulse(e.id(), part, opts.impulse);
    }
    e.add<Ragdolled>(); // physics drops the character controller at its next step
    g_active[e.id()] = std::move(a);
    std::string by;
    if (opts.by == kTerrainBodyId) by = "terrain";
    else if (opts.by && world.ecs().is_alive(opts.by)) by = nameOf(flecs::entity(world.ecs(), opts.by));
    g_events.push_back({nameOf(e), opts.stagger ? "stagger" : "start", opts.cause, by, opts.speed});
    return "";
}

std::string stop(World& world, Physics& physics, flecs::entity e, float blend, bool getUpClip) {
    (void)world;
    auto it = g_active.find(e.id());
    if (it == g_active.end()) return "isn't a ragdoll";
    Active& a = it->second;
    Animator* an = e.try_get_mut<Animator>();
    Transform* t = e.try_get_mut<Transform>();
    std::vector<BodyPose> pose;
    float speed = 0;
    bool posed = physics.ragdollPose(e.id(), pose, speed);
    physics.stopRagdoll(e.id());
    std::string clip;
    float clipSeconds = 0;
    if (an && t && an->skinData && posed) {
        const SkinData& sk = *an->skinData;
        float4x4 Eold = trs(t->pos, t->rot, t->scale);
        std::vector<float4x4> global;
        jointsFromBodies(a, sk, pose, Eold, global);
        // How it lies: the chest's up says where the head points, its forward whether it faces the sky.
        const auto& parts = a.plan->physics->parts;
        const float3& F = a.plan->forward;
        int c = a.plan->chest;
        quat delta = pose[c].rot * conj(parts[c].rest.rot); // model directions -> world, as the chest lies now
        float3 head = delta.rotate({0, 1, 0}), chestFwd = delta.rotate(F);
        float3 headFlat{head.x, 0, head.z};
        bool lying = length(headFlat) > 0.6f;
        float3 faceDir = lying ? headFlat : float3{chestFwd.x, 0, chestFwd.z};
        if (getUpClip && lying) {
            bool onBack = chestFwd.y > 0;
            clip = onBack ? "getup_back" : "getup_front";
            int ci = sk.clipIndex(clip);
            if (ci < 0) clip.clear();
            else {
                clipSeconds = sk.clips[ci].duration;
                faceDir = onBack ? -headFlat : headFlat; // the clips get up facing the feet (back) or the head (front)
            }
        }
        // Stand where the pelvis lies, on the ground, not inside a car (or a crate) it lies against.
        float3 hip = pose[0].pos;
        float3 at{hip.x, groundBelow(physics, hip, e.id(), t->pos.y), hip.z};
        const Character* ch = e.try_get<Character>();
        float cr = ch ? ch->radius : 0.3f, chh = ch ? ch->height : 1.8f;
        for (int step = 0; step < 16; ++step) {
            auto over = physics.overlapsUpright(at + float3{0, 0.05f, 0}, cr, chh, e.id());
            if (over.empty()) break;
            float3 away;
            for (auto& [id, pos] : over) away += normalize(float3{at.x - pos.x, 0, at.z - pos.z});
            if (length(away) < 0.1f) away = {1, 0, 0};
            at = at + normalize(away) * 0.3f;
            at.y = groundBelow(physics, at, e.id(), at.y);
        }
        if (auto w = water::surface(at.x, at.z); w && w->height - at.y > chh * 0.7f)
            at.y = w->height - chh * 0.72f; // out of its depth: comes up swimming, not standing on the bottom
        Transform nt = *t;
        nt.pos = at;
        if (length(faceDir) > 0.1f) {
            float yaw = std::atan2(faceDir.x, faceDir.z) - std::atan2(F.x, F.z);
            nt.rot = quatFromEuler({0, yaw * kRadToDeg, 0});
        }
        float4x4 Enew = trs(nt.pos, nt.rot, nt.scale);
        float4x4 toNew = inverse(Enew) * Eold;
        size_t n = sk.joints.size();
        for (auto& g : global) g = toNew * g;
        // The lying pose as the animation's last frame: whatever plays next fades in from it.
        an->fromT.resize(n), an->fromR.resize(n), an->fromS.resize(n);
        for (size_t j = 0; j < n; ++j) {
            const Joint& J = sk.joints[j];
            float4x4 parent = J.parent >= 0 ? global[J.parent] : J.base;
            decompose(inverse(parent) * global[j], an->fromT[j], an->fromR[j], an->fromS[j]);
        }
        an->lastT = an->fromT, an->lastR = an->fromR, an->lastS = an->fromS;
        if (!clip.empty()) {
            AnimationDesc g;
            g.clip = clip;
            g.loop = false;
            g.fade = std::max(blend, 0.05f);
            an->override = g; // the clip change fades from lastT/R/S, the lying pose
        } else {
            an->fadeTotal = an->fadeLeft = std::max(blend, 0.f);
        }
        an->hasLastPos = false; // the jump to the ground isn't walking speed
        an->moveSpeed = 0;
        *t = nt;
        e.modified<Transform>();
        e.modified<Animator>();
    }
    std::string cause = a.cause;
    g_active.erase(it);
    // Last: adding or removing components moves the entity to another table, which leaves `an` and `t` dangling.
    e.remove<Ragdolled>();
    if (!clip.empty()) {
        e.add<GettingUp>();
        g_rising[e.id()] = {0, clipSeconds + 1.f, cause};
    } else {
        g_events.push_back({nameOf(e), "get_up", cause, "", 0});
    }
    return "";
}

std::string impulse(Physics& physics, flecs::entity e, const std::string& part, float3 imp) {
    auto it = g_active.find(e.id());
    if (it == g_active.end()) return "isn't a ragdoll (ragdoll.start first)";
    int idx = -1;
    if (!part.empty()) {
        const auto& parts = it->second.plan->physics->parts;
        for (size_t i = 0; i < parts.size(); ++i)
            if (parts[i].joint == part) idx = (int)i;
        if (idx < 0) return "no ragdoll part '" + part + "'";
    }
    physics.ragdollImpulse(e.id(), idx, imp);
    return "";
}

nlohmann::json state(World& world, flecs::entity e) {
    (void)world;
    nlohmann::json j = {{"active", false}};
    RagdollDesc d = descOf(e);
    j["enabled"] = d.enabled;
    if (e.has<Dead>()) j["dead"] = true;
    auto it = g_active.find(e.id());
    const Animator* an = e.try_get<Animator>();
    std::shared_ptr<Plan> plan;
    if (it != g_active.end()) {
        const Active& a = it->second;
        plan = a.plan;
        j["active"] = true;
        j["mode"] = a.stagger ? "stagger" : "limp";
        j["tone"] = std::round(a.tone * 100) / 100;
        j["cause"] = a.cause;
        j["time"] = a.time;
        j["still"] = a.still;
        j["speed"] = a.speed;
    } else if (g_rising.count(e.id())) {
        j["mode"] = "getting_up";
        if (an && an->override) j["clip"] = an->override->clip;
    }
    if (!plan && an && an->skinData && e.has<Transform>()) {
        std::string err;
        plan = planFor(an->skinData, e.get<Transform>().scale, d, err);
        if (!err.empty()) j["error"] = err;
    }
    if (plan) {
        nlohmann::json parts = nlohmann::json::array();
        for (const RagdollPart& p : plan->physics->parts)
            parts.push_back({{"joint", p.joint}, {"mass", std::round(p.mass * 10) / 10},
                             {"radius", std::round(p.radius * 1000) / 1000},
                             {"length", std::round(length(p.b - p.a) * 1000) / 1000},
                             {"joint_type", p.parent < 0 ? "root" : p.hinge ? "hinge" : "swing-twist"}});
        j["parts"] = parts;
    }
    return j;
}

std::string partJoint(flecs::entity e, int part) {
    auto it = g_active.find(e.id());
    if (it == g_active.end() || part < 0 || part >= (int)it->second.plan->physics->parts.size()) return "";
    return it->second.plan->physics->parts[part].joint;
}

void kill(flecs::entity e) {
    if (auto it = g_active.find(e.id()); it != g_active.end()) {
        it->second.dead = true;
        it->second.stagger = false;
    }
}

std::optional<BoneHit> hitTest(World& world, Physics& physics, flecs::entity e, float3 origin, float3 dir,
                               float maxDist) {
    (void)world;
    const Animator* an = e.try_get<Animator>();
    const Transform* t = e.try_get<Transform>();
    if (!an || !an->skinData || !t) return std::nullopt;
    const SkinData& sk = *an->skinData;
    std::shared_ptr<Plan> plan;
    std::vector<BodyPose> bodies;
    if (auto it = g_active.find(e.id()); it != g_active.end()) {
        plan = it->second.plan;
        float speed;
        physics.ragdollPose(e.id(), bodies, speed);
    } else {
        std::string err;
        plan = planFor(an->skinData, t->scale, descOf(e), err);
        if (an->skin.size() != sk.joints.size()) return std::nullopt;
    }
    if (!plan) return std::nullopt;
    float4x4 E = trs(t->pos, t->rot, t->scale);
    float3 d = normalize(dir);
    std::optional<BoneHit> best;
    const auto& parts = plan->physics->parts;
    for (size_t i = 0; i < parts.size(); ++i) {
        BodyPose frame;
        if (i < bodies.size()) frame = bodies[i];
        else {
            int j = plan->partJoint[i];
            float4x4 W = E * an->skin[j] * inverse(sk.joints[j].inverseBind);
            frame = {matPos(W), matRot(W)};
        }
        float3 a = frame.pos + frame.rot.rotate(parts[i].a), b = frame.pos + frame.rot.rotate(parts[i].b);
        float r = parts[i].radius * 1.1f;
        // Closest approach between the ray and the segment a-b.
        float3 u = b - a, w0 = origin - a;
        float aa = dot(d, d), bb = dot(d, u), cc = dot(u, u), dd = dot(d, w0), ee = dot(u, w0);
        float den = aa * cc - bb * bb;
        float sc = den > 1e-6f ? (bb * ee - cc * dd) / den : 0.f;
        float tc = cc > 1e-6f ? std::clamp((ee + sc * bb) / cc, 0.f, 1.f) : 0.f;
        sc = std::max(0.f, dot(a + u * tc - origin, d)); // re-project with the clamped segment point
        float3 closest = origin + d * sc, onBone = a + u * tc;
        float miss = length(closest - onBone);
        if (miss > r) continue;
        float enter = sc - std::sqrt(std::max(0.f, r * r - miss * miss));
        if (enter < 0 || enter > maxDist || (best && enter >= best->dist)) continue;
        best = BoneHit{parts[i].joint, (int)i, enter, origin + d * enter};
    }
    return best;
}

void onPhysicsEvent(World& world, Physics& physics, const PhysicsEvent& ev) {
    if (ev.kind != PhysicsEvent::Struck) return;
    flecs::entity e(world.ecs(), ev.a);
    if (!e.is_alive() || e.has<Ragdolled>() || !e.has<Animator>()) return;
    RagdollDesc d = descOf(e);
    if (!d.enabled || d.impact <= 0 || ev.speed < d.impact) return;
    StartOptions o;
    o.cause = "struck";
    o.by = ev.b;
    o.speed = ev.speed;
    o.struck = ev.velocity; // low parts are swept along faster: it folds over the bonnet (see start)
    o.stagger = ev.speed < d.impact * 1.6f; // a knock, not a hit: it tries to stay on its feet
    if (!o.stagger) o.velocity = {0, std::clamp(0.8f + ev.speed * 0.15f, 0.f, 4.f), 0};
    if (std::string err = start(world, physics, e, o); !err.empty())
        log::write(log::Level::Warn, "ragdoll", "can't ragdoll after a hit: " + err, nameOf(e));
}

void update(World& world, Physics& physics, float dt) {
    auto t0 = std::chrono::steady_clock::now();
    g_dt = dt > 0 ? dt : g_dt;

    // Get-up clips that have played out: back to the animation prop.
    std::vector<uint64_t> risen;
    for (auto& [id, r] : g_rising) {
        r.elapsed += dt;
        flecs::entity e(world.ecs(), id);
        const Animator* an = e.is_alive() ? e.try_get<Animator>() : nullptr;
        bool done = !an || !an->override || r.elapsed > r.limit || (r.elapsed > 0.2f && an->finished);
        if (done) risen.push_back(id);
    }
    for (uint64_t id : risen) {
        std::string cause = g_rising[id].cause;
        flecs::entity e(world.ecs(), id);
        endRising(e);
        if (e.is_alive()) g_events.push_back({nameOf(e), "get_up", cause, "", 0});
    }

    // Falls: in the air and falling fast.
    std::vector<flecs::entity> falling;
    world.ecs().each([&](flecs::entity e, const Character&, const Animator&) {
        if (e.has<Ragdolled>() || e.has<Driving>()) return;
        RagdollDesc d = descOf(e);
        if (!d.enabled || d.fall <= 0) return;
        CharacterState cs = physics.character(e.id());
        if (cs.exists && !cs.grounded && !cs.swimming && cs.velocity.y < -d.fall) falling.push_back(e);
    });
    for (flecs::entity e : falling) {
        StartOptions o;
        o.cause = "fall";
        o.speed = -physics.character(e.id()).velocity.y;
        if (std::string err = start(world, physics, e, o); !err.empty())
            log::write(log::Level::Warn, "ragdoll", "can't ragdoll in a fall: " + err, nameOf(e));
    }

    std::vector<uint64_t> gone, getUp, recovered, swim;
    uint32_t bodyCount = 0;
    std::vector<Physics::RagdollBody> bodies;
    std::vector<BodyPose> pose;
    std::vector<float4x4> global;
    std::vector<float> tone;
    for (auto& [id, a] : g_active) {
        flecs::entity e(world.ecs(), id);
        Animator* an = e.is_alive() ? e.try_get_mut<Animator>() : nullptr;
        Transform* t = e.is_alive() ? e.try_get_mut<Transform>() : nullptr;
        if (!an || !t || !an->skinData || !physics.ragdollBodies(id, bodies)) {
            gone.push_back(id);
            continue;
        }
        size_t np = bodies.size();
        bodyCount += (uint32_t)np;
        pose.resize(np);
        float speed = 0;
        for (size_t i = 0; i < np; ++i) pose[i] = bodies[i].pose, speed = std::max(speed, length(bodies[i].velocity));
        a.time += dt;
        a.speed = speed;
        a.still = speed < 0.35f ? a.still + dt : 0.f;
        const auto& parts = a.plan->physics->parts;

        // Muscles.
        float3 pelvisUp = (bodies[0].pose.rot * conj(parts[0].rest.rot)).rotate({0, 1, 0});
        if (a.stagger && pelvisUp.y < 0.65f) a.stagger = false, a.time = std::max(a.time, 0.15f); // lost it: going down
        bool staggering = a.stagger && a.time < kStaggerTime;
        a.tone = a.still > 0.3f ? kLimpTone : kLimpTone + (a.muscle - kLimpTone) * std::exp(-a.time / kToneFade);
        if (a.dead) a.tone = std::min(a.tone, 0.25f * std::exp(-a.time / 0.25f)); // a last flinch, then nothing
        tone.assign(np, a.tone);
        if (staggering) // legs carry the whole body (their muscles are sized for the leg alone), the rest holds on
            for (size_t i = 0; i < np; ++i) tone[i] = a.plan->leg[i] ? 6.f : 1.f;
        physics.ragdollDrive(id, a.target, tone);
        if (staggering) {
            // Balance, standing in for the steps a person takes to catch a shove: the trunk is pulled upright and the
            // push is soaked up, less and less as the stagger runs out (a hard enough shove still wins).
            // The centre of mass is steered back over the feet with limited strength (kBalance m/s²), turning the
            // body about its feet rather than sliding it, and the trunk is kept upright.
            constexpr float kBalance = 7.f;
            float k = 1.f - a.time / kStaggerTime;
            float3 com, comVel, feet;
            float mass = 0, nFeet = 0;
            for (size_t p = 0; p < np; ++p) {
                com += bodies[p].pose.pos * parts[p].mass, comVel += bodies[p].velocity * parts[p].mass;
                mass += parts[p].mass;
                if (a.plan->foot[p]) feet += bodies[p].pose.pos, nFeet += 1;
            }
            com = com * (1.f / mass), comVel = comVel * (1.f / mass);
            if (nFeet > 0) {
                feet = feet * (1.f / nFeet);
                float3 off{com.x - feet.x, 0, com.z - feet.z};
                float3 dv = off * -4.f - float3{comVel.x, 0, comVel.z}; // spring back, critically damped-ish
                float maxDv = kBalance * k * dt;
                if (length(dv) > maxDv) dv = normalize(dv) * maxDv;
                float comH = std::max(0.3f, com.y - feet.y);
                float upright = 1.f - std::exp(-dt * 10.f * k);
                for (size_t p = 0; p < np; ++p) {
                    if (a.plan->foot[p]) continue;
                    float h = std::clamp((bodies[p].pose.pos.y - feet.y) / comH, 0.f, 1.6f);
                    float3 ang;
                    if (parts[p].torso) {
                        float3 pu = (bodies[p].pose.rot * conj(parts[p].rest.rot)).rotate({0, 1, 0});
                        ang = (cross(pu, float3{0, 1, 0}) * 6.f - bodies[p].angular) * upright;
                    }
                    physics.ragdollAddVelocity(id, (int)p, dv * h, ang);
                }
            }
        } else if (a.stagger) { // the stagger is over: on its feet, or down
            a.stagger = false;
            float3 up = pelvisUp;
            float h = pose[0].pos.y - groundBelow(physics, pose[0].pos, id, pose[0].pos.y - a.hipHeight);
            if (up.y > 0.85f && h > 0.75f * a.hipHeight && speed < 2.f) recovered.push_back(id);
        }

        // The entity follows the pelvis (cameras, culling, AI and saves see where the body is).
        t->pos = pose[0].pos - float3{0, a.hipHeight, 0};
        e.modified<Transform>();
        const SkinData& sk = *an->skinData;
        jointsFromBodies(a, sk, pose, trs(t->pos, t->rot, t->scale), global);
        an->prevSkin.swap(an->skin);
        an->skin.resize(global.size());
        for (size_t j = 0; j < global.size(); ++j) an->skin[j] = global[j] * sk.joints[j].inverseBind;
        if (an->prevSkin.size() != an->skin.size()) an->prevSkin = an->skin;
        RagdollDesc d = descOf(e);
        // In water out of its depth it swims once the hit has worn off (it would never lie still among the waves).
        bool deep = false;
        if (auto w = water::surface(pose[0].pos.x, pose[0].pos.z); w && w->height > pose[0].pos.y - 0.3f)
            deep = w->height - groundBelow(physics, pose[0].pos, id, w->height - 10.f) > 1.2f;
        if (a.dead) {
        } else if (d.getUp > 0 && deep && a.time > 1.5f) swim.push_back(id);
        else if (d.getUp > 0 && a.still >= d.getUp && a.time > 1.f) getUp.push_back(id);
    }
    for (uint64_t id : swim) stop(world, physics, flecs::entity(world.ecs(), id), 0.5f, /*getUpClip=*/false);
    for (uint64_t id : gone) {
        physics.stopRagdoll(id);
        flecs::entity e(world.ecs(), id);
        g_active.erase(id);
        if (e.is_alive()) e.remove<Ragdolled>();
    }
    for (uint64_t id : recovered) {
        stop(world, physics, flecs::entity(world.ecs(), id), 0.3f, /*getUpClip=*/false);
        if (!g_events.empty() && g_events.back().event == "get_up") g_events.back().event = "recover";
    }
    for (uint64_t id : getUp) stop(world, physics, flecs::entity(world.ecs(), id), 0.3f, true);
    g_stats.active = (uint32_t)g_active.size();
    g_stats.rising = (uint32_t)g_rising.size();
    g_stats.bodies = bodyCount;
    g_stats.plans = (uint32_t)g_plans.size();
    g_stats.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void clear(World& world) {
    for (auto& [id, a] : g_active) {
        flecs::entity e(world.ecs(), id);
        if (e.is_alive()) e.remove<Ragdolled>();
    }
    g_active.clear();
    std::vector<uint64_t> rising;
    for (auto& [id, r] : g_rising) rising.push_back(id);
    for (uint64_t id : rising) endRising(flecs::entity(world.ecs(), id));
    g_events.clear();
}

} // namespace kairn::ragdoll
