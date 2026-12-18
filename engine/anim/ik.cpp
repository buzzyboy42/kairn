// Inverse kinematics on the animated pose (see ik.h). Two-bone limbs are solved analytically: the middle joint
// (knee, elbow) goes where the two bone lengths meet, on the side the pole points to, then each bone turns by the
// smallest rotation onto its new direction (so the clip's twist is kept).
#include "anim/ik.h"

#include "anim/pose.h"
#include "assets/model.h"
#include "physics/physics.h"
#include "world/world.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>

namespace kairn::ik {
namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}
bool has(const std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words)
        if (s.find(w) != std::string::npos) return true;
    return false;
}

float3 lerp3(float3 a, float3 b, float f) { return a + (b - a) * f; }

// The smallest rotation taking direction u onto direction v.
quat fromTo(float3 u, float3 v) {
    u = normalize(u), v = normalize(v);
    float d = dot(u, v);
    if (d < -0.9999f) {
        float3 axis = std::abs(u.x) < 0.9f ? cross(u, {1, 0, 0}) : cross(u, {0, 1, 0});
        return axisAngle(axis, kPi);
    }
    float3 c = cross(u, v);
    return normalize(quat{c.x, c.y, c.z, 1 + d});
}

float angleOf(quat q) { return 2.f * std::acos(std::clamp(std::abs(q.w), 0.f, 1.f)); }

// q's rotation scaled to k of its angle, at most `maxAngle` radians.
quat scaled(quat q, float k, float maxAngle = kPi) {
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    float angle = angleOf(q);
    float sinHalf = std::sqrt(std::max(0.f, 1.f - q.w * q.w));
    if (angle < 1e-5f || sinHalf < 1e-6f) return {};
    float3 axis{q.x / sinHalf, q.y / sinHalf, q.z / sinHalf};
    return axisAngle(axis, std::min(angle * k, maxAngle));
}

// Model-space rotation of joint j's parent frame (the armature node for a root).
quat parentRot(const SkinData& sk, const std::vector<float4x4>& G, int j) {
    int p = sk.joints[j].parent;
    return normalize(p >= 0 ? matRot(G[p]) : matRot(sk.joints[j].base));
}

// Turns joint j (model space) by R: rewrites its local rotation.
void turn(const SkinData& sk, const std::vector<float4x4>& G, std::vector<quat>& r, int j, quat R) {
    r[j] = normalize(conj(parentRot(sk, G, j)) * R * normalize(matRot(G[j])));
}

// Two-bone IK: joints a (hip / shoulder), b (knee / elbow), c (ankle / wrist); c goes to `target` (model space)
// with b bending toward `pole`. G must be the current model-space pose; it is stale afterwards.
void twoBone(const SkinData& sk, std::vector<float4x4>& G, std::vector<quat>& r, int a, int b, int c, float3 target,
             float3 pole) {
    float3 pa = matPos(G[a]), pb = matPos(G[b]), pc = matPos(G[c]);
    float l1 = length(pb - pa), l2 = length(pc - pb);
    if (l1 < 1e-4f || l2 < 1e-4f) return;
    float3 toT = target - pa;
    float d = length(toT);
    if (d < 1e-4f) return;
    float3 u = toT * (1.f / d);
    d = std::clamp(d, std::abs(l1 - l2) + 1e-3f, l1 + l2 - 1e-4f);
    float x = (l1 * l1 - l2 * l2 + d * d) / (2 * d);
    float h = std::sqrt(std::max(0.f, l1 * l1 - x * x));
    float3 pv = pole - u * dot(pole, u);
    if (length(pv) < 1e-5f) pv = std::abs(u.y) < 0.9f ? cross(u, {0, 1, 0}) : cross(u, {1, 0, 0});
    pv = normalize(pv);
    float3 elbow = pa + u * x + pv * h;
    quat R1 = fromTo(pb - pa, elbow - pa);
    float3 pc1 = pa + R1.rotate(pc - pa);
    quat R2 = fromTo(pc1 - elbow, pa + u * d - elbow);
    // b's parent is a or below it, so R1 turned it too.
    int bp = sk.joints[b].parent;
    quat parentB = R1 * (bp >= 0 ? normalize(matRot(G[bp])) : quat{});
    quat newB = R2 * R1 * normalize(matRot(G[b]));
    turn(sk, G, r, a, R1);
    r[b] = normalize(conj(parentB) * newB);
}

std::shared_ptr<const Rig> findRig(const SkinData& sk) {
    auto rig = std::make_shared<Rig>();
    size_t n = sk.joints.size();
    std::vector<float4x4> rest(n);
    for (size_t j = 0; j < n; ++j) {
        const Joint& J = sk.joints[j];
        rest[j] = (J.parent >= 0 ? rest[J.parent] : J.base) * trs(J.t, J.r, J.s);
    }
    auto side = [&](int j) { return matPos(rest[j]).x > 0 ? 1 : 0; }; // models face -Z: +X is the right
    auto parentOf = [&](int j) { return j >= 0 ? sk.joints[j].parent : -1; };
    for (size_t j = 0; j < n; ++j) {
        std::string nm = lower(sk.joints[j].name);
        if (has(nm, {"toe", "finger", "thumb", "index", "middle", "ring", "pinky", "end", "twist"})) continue;
        if (rig->hips < 0 && has(nm, {"hips", "pelvis"})) rig->hips = (int)j;
        if (rig->head < 0 && nm.find("head") != std::string::npos) rig->head = (int)j;
        if (rig->neck < 0 && nm.find("neck") != std::string::npos) rig->neck = (int)j;
        if (has(nm, {"foot", "ankle"})) {
            int s = side((int)j);
            if (rig->foot[s] < 0) {
                rig->foot[s] = (int)j;
                rig->shin[s] = parentOf((int)j);
                rig->thigh[s] = parentOf(rig->shin[s]);
                rig->ankle[s] = std::max(0.f, matPos(rest[j]).y);
            }
        }
        if (has(nm, {"hand", "wrist"})) {
            int s = side((int)j);
            if (rig->hand[s] < 0) {
                rig->hand[s] = (int)j;
                rig->forearm[s] = parentOf((int)j);
                rig->upperArm[s] = parentOf(rig->forearm[s]);
            }
        }
    }
    if (rig->hips < 0 && n > 0) rig->hips = 0;
    // The chest: the nearest ancestor of the neck / head named like a chest or spine.
    for (int j = parentOf(rig->neck >= 0 ? rig->neck : rig->head); j >= 0; j = parentOf(j)) {
        if (has(lower(sk.joints[j].name), {"chest", "spine", "torso"})) {
            rig->chest = j;
            break;
        }
    }
    if (rig->head >= 0) rig->headRest = normalize(matRot(rest[rig->head]));
    for (int s = 0; s < 2; ++s) {
        if (rig->upperArm[s] < 0 || rig->forearm[s] < 0) rig->hand[s] = -1;
        if (rig->thigh[s] < 0 || rig->shin[s] < 0) rig->foot[s] = -1;
    }
    return rig;
}

float ease(float cur, float target, float rate, float dt) { return cur + (target - cur) * std::min(1.f, dt * rate); }

} // namespace

std::shared_ptr<const Rig> rigFor(const SkinData& sk, uint64_t modelSerial) {
    static std::mutex m;
    static std::unordered_map<uint64_t, std::shared_ptr<const Rig>> cache;
    std::lock_guard lock(m);
    auto& slot = cache[modelSerial];
    if (!slot) slot = findRig(sk);
    return slot;
}

void globals(const SkinData& sk, const std::vector<float3>& t, const std::vector<quat>& r, const std::vector<float3>& s,
             std::vector<float4x4>& out) {
    size_t n = sk.joints.size();
    out.resize(n);
    for (size_t j = 0; j < n; ++j) {
        const Joint& J = sk.joints[j];
        float4x4 local = trs(t[j], r[j], s[j]);
        out[j] = (J.parent >= 0 ? out[J.parent] : J.base) * local;
    }
}

void prepare(World& world, Physics& physics, float3 eye) {
    world.ecs().each([&](flecs::entity e, Animator& an, const Transform& tr) {
        AnimIk& ik = an.ik;
        ik.world = trs(tr.pos, tr.rot, tr.scale);
        const AnimationDesc& d = an.desc;
        bool feet = false;
        if (d.ikFeet && e.has<Character>() && !e.has<Ragdolled>() && !e.has<GettingUp>() && !e.has<Driving>() &&
            !e.has<Hidden>() && an.skin.size() && length(tr.pos - eye) < kFeetRange) {
            CharacterState cs = physics.character(e.id());
            feet = cs.exists && cs.grounded && !cs.swimming;
        }
        ik.feetWanted = feet;
        if (feet || ik.feetWeight > 0.001f) {
            for (AnimIk::Foot& f : ik.feet) {
                f.hit = false;
                float dx = f.last.x - tr.pos.x, dz = f.last.z - tr.pos.z;
                if (!feet || dx * dx + dz * dz > 1.5f * 1.5f) continue; // no foot last frame (or a teleport)
                float3 from{f.last.x, tr.pos.y + 0.6f, f.last.z};
                if (auto hit = physics.raycast(from, {0, -1, 0}, 1.4f, e.id(), true)) {
                    f.hit = true;
                    f.ground = hit->pos;
                    f.normal = hit->normal;
                }
            }
        }
        if (ik.lookEntity) {
            flecs::entity t(world.ecs(), ik.lookEntity);
            const Transform* tt = t.is_alive() ? t.try_get<Transform>() : nullptr;
            if (!tt) ik.lookEntity = 0, ik.lookTarget = 0;
            else ik.lookPos = tt->pos + float3{0, t.has<Character>() ? (t.has<Ragdolled>() ? 0.3f : 1.55f) : 0.f, 0};
        }
        if (!d.ikLook || e.has<Ragdolled>()) ik.lookWeight = 0;
    });
}

void apply(const SkinData& sk, const Rig& rig, Animator& an, float dt, std::vector<float3>& t, std::vector<quat>& r,
           const std::vector<float3>& s, std::vector<float4x4>& G) {
    AnimIk& ik = an.ik;
    const AnimationDesc& d = an.desc;
    ik.solved = 0;
    ik.feetWeight = ease(ik.feetWeight, ik.feetWanted && rig.legs() ? 1.f : 0.f, 6.f, dt);
    bool supportOk = d.ikHands && ik.gripJoint >= 0 && ik.gripJoint < (int)sk.joints.size();
    ik.supportWeight = ease(ik.supportWeight, supportOk ? ik.supportTarget : 0.f, 10.f, dt);
    ik.lookWeight = ease(ik.lookWeight, d.ikLook && rig.head >= 0 ? ik.lookTarget : 0.f, 5.f, dt);
    globals(sk, t, r, s, G);
    float4x4 inv = inverse(ik.world);

    // Feet: each ankle goes up or down to the ground under it, keeping the clip's lift; the hips drop to the lower.
    if (ik.feetWeight > 0.001f && rig.legs()) {
        float w = ik.feetWeight;
        float off[2] = {0, 0}, lift[2] = {0, 0};
        float3 nM[2] = {{0, 1, 0}, {0, 1, 0}};
        for (int i = 0; i < 2; ++i) {
            const AnimIk::Foot& f = ik.feet[i];
            float3 p = matPos(G[rig.foot[i]]);
            lift[i] = std::max(0.f, p.y - rig.ankle[i]);
            if (!f.hit) continue;
            float3 g = inv.transformPoint(f.ground);
            float3 n = normalize(inv.transformDir(f.normal));
            if (n.y < 0.35f) continue; // a wall, not ground
            nM[i] = n;
            float gy = g.y - (n.x * (p.x - g.x) + n.z * (p.z - g.z)) / n.y; // the ground plane under the ankle
            off[i] = std::clamp(gy + rig.ankle[i] + lift[i] - p.y, -0.5f, 0.5f);
        }
        float drop = std::clamp(std::min({off[0], off[1], 0.f}), -0.45f, 0.f) * w;
        ik.pelvis = ease(ik.pelvis, drop, 12.f, dt);
        if (std::abs(ik.pelvis) > 1e-4f) {
            t[rig.hips] = t[rig.hips] + conj(parentRot(sk, G, rig.hips)).rotate({0, ik.pelvis, 0});
            globals(sk, t, r, s, G);
        }
        for (int i = 0; i < 2; ++i) {
            int a = rig.thigh[i], b = rig.shin[i], c = rig.foot[i];
            float delta = off[i] * w - ik.pelvis;
            ik.feet[i].offset = delta;
            float3 pa = matPos(G[a]), pb = matPos(G[b]), pc = matPos(G[c]);
            if (std::abs(delta) > 1e-4f) {
                float3 axis = normalize(pc - pa);
                float3 pole = (pb - pa) - axis * dot(pb - pa, axis);
                pole = length(pole) > 1e-3f ? normalize(pole) + float3{0, 0, -0.2f} : float3{0, 0, -1}; // knees bend forward
                twoBone(sk, G, r, a, b, c, pc + float3{0, delta, 0}, pole);
                globals(sk, t, r, s, G);
            }
            // Lay the foot flat on the ground while it is planted (not while the clip lifts it).
            float k = w * std::clamp(1.f - lift[i] / 0.12f, 0.f, 1.f);
            if (ik.feet[i].hit && k > 0.01f) {
                quat R = scaled(fromTo({0, 1, 0}, nM[i]), k, 30.f * kDegToRad);
                turn(sk, G, r, c, R);
                globals(sk, t, r, s, G);
            }
            ++ik.solved;
        }
    } else {
        ik.pelvis = ease(ik.pelvis, 0.f, 12.f, dt);
        ik.feet[0].offset = ik.feet[1].offset = 0;
    }

    // Weapon placement while aiming (ik.hold): keep the clip's aim direction, but put the weapon where people hold
    // one (a pistol centered at arm's length, a rifle's stock in the shoulder pocket, the upper body turned a little
    // away from the support side), then move the gun arm to it.
    // The grip's side (1 = right), from the rig (the gun can cross the middle, e.g. while reloading).
    int gs = !supportOk ? 0
             : rig.hand[1] == ik.gripJoint || rig.forearm[1] == ik.gripJoint ? 1
             : rig.hand[0] == ik.gripJoint || rig.forearm[0] == ik.gripJoint ? 0
             : matPos(G[ik.gripJoint]).x > 0 ? 1 : 0;
    ik.reloadWeight = ease(ik.reloadWeight, ik.reload >= 0 ? 1.f : 0.f, 8.f, dt);
    if (supportOk && ik.hold > 0 && an.upper > 0.01f && rig.hand[gs] == ik.gripJoint) {
        float w = an.upper, sg = gs == 1 ? 1.f : -1.f, rw = ik.reloadWeight;
        int up = rig.upperArm[gs], fore = rig.forearm[gs], hand = rig.hand[gs];
        float4x4 gripOff = trs(ik.gripPos, ik.gripRot, {1, 1, 1});
        float4x4 gunNow = G[hand] * gripOff;
        float3 dir = normalize(gunNow.transformDir({0, 0, -1}));
        float3 upv = normalize(gunNow.transformDir({0, 1, 0}));
        if (rig.chest >= 0) { // bladed stance: the chest turns toward the gun side, the head stays on the target
            float twist = (ik.hold == 2 ? 30.f : 10.f) * kDegToRad * w * (1.f - rw) * -sg;
            turn(sk, G, r, rig.chest, axisAngle({0, 1, 0}, twist));
            globals(sk, t, r, s, G);
            int headish = rig.neck >= 0 ? rig.neck : rig.head;
            if (headish >= 0) {
                turn(sk, G, r, headish, axisAngle({0, 1, 0}, -twist));
                globals(sk, t, r, s, G);
            }
        }
        float3 sh = matPos(G[up]);
        float3 other = rig.upperArm[1 - gs] >= 0 ? matPos(G[rig.upperArm[1 - gs]]) : float3{-sh.x, sh.y, sh.z};
        float3 mid = (sh + other) * 0.5f;
        float reach = length(matPos(G[fore]) - sh) + length(matPos(G[hand]) - matPos(G[fore]));
        float3 z = dir * -1.f, x = normalize(cross(upv, z)), y = cross(z, x);
        quat Rg = normalize(quatFromBasis(x, y, z));
        float3 gunPos;
        if (ik.hold == 2) {
            float3 pocket = sh + (mid - sh) * 0.45f + float3{0, -0.05f, 0} + dir * 0.03f;
            gunPos = pocket - Rg.rotate(ik.stock);
        } else {
            gunPos = mid + float3{0, -0.07f, 0} + dir * (reach * 0.9f) + x * (0.02f * sg);
        }
        // Recoil: the muzzle kicks up about the grip and the gun comes back a little.
        if (ik.recoil != 0) {
            Rg = normalize(Rg * axisAngle({1, 0, 0}, ik.recoil * kDegToRad * (1.f - rw)));
            gunPos = gunPos - dir * (ik.recoil * 0.004f * (1.f - rw));
        }
        // Reloading: the gun comes down in front of the chest, muzzle up and forward, rolled so the magazine well
        // faces the support hand.
        if (rw > 0.001f) {
            float3 rpos = mid + float3{-0.05f * sg, -0.3f, -0.3f};
            float3 rz = normalize(float3{0, -0.45f, 1.f}); // the barrel (-Z) points forward and up
            float3 rup = normalize(float3{0.6f * sg, 1.f, 0});
            float3 rx = normalize(cross(rup, rz)), ry = cross(rz, rx);
            quat Rr = normalize(quatFromBasis(rx, ry, rz));
            gunPos = lerp3(gunPos, rpos, rw);
            Rg = anim::nlerp(Rg, Rr, rw);
        }
        float4x4 joint = trs(gunPos, Rg, {1, 1, 1}) * inverse(gripOff);
        float3 pole = normalize(float3{0.7f * sg, -1.f, 0.2f}); // the elbow down and out
        twoBone(sk, G, r, up, fore, hand, lerp3(matPos(G[hand]), matPos(joint), w), pole);
        globals(sk, t, r, s, G);
        quat cur = normalize(matRot(G[hand]));
        turn(sk, G, r, hand, scaled(normalize(normalize(matRot(joint)) * conj(cur)), w));
        globals(sk, t, r, s, G);
        ++ik.solved;
    }

    // Support hand: the hand on the other side of the grip joint reaches the weapon's support point.
    if (ik.supportWeight > 0.001f && supportOk) {
        int s2 = 1 - gs; // the grip is on the right: support with the left
        int a = rig.upperArm[s2], b = rig.forearm[s2], c = rig.hand[s2];
        if (a >= 0 && b >= 0 && c >= 0 && c != ik.gripJoint) {
            float4x4 gun = G[ik.gripJoint] * trs(ik.gripPos, ik.gripRot, {1, 1, 1});
            float3 goal = gun.transformPoint(ik.support);
            if (ik.reload >= 0) {
                // The magazine change (combat's magPhase matches): to the magazine (it drops at 0.14), to the hip for a
                // new one (in hand from 0.4), up under the well, in (0.8), back to the support point.
                float3 under = gun.transformPoint(ik.magPos - float3{0, ik.magDrop + 0.05f, 0});
                float3 below = gun.transformPoint(ik.magPos - float3{0, ik.magDrop + 0.2f, 0});
                float3 hip = rig.hips >= 0 ? matPos(G[rig.hips]) : float3{0, 0.95f, 0};
                float3 pouch = hip + float3{(s2 == 0 ? -1.f : 1.f) * 0.2f, -0.04f, -0.06f};
                struct Key {
                    float t;
                    float3 p;
                } keys[] = {{0.f, goal},   {0.12f, under}, {0.18f, under}, {0.36f, pouch}, {0.44f, pouch},
                            {0.66f, below}, {0.8f, under},  {0.86f, under}, {1.f, goal}};
                float p = std::clamp(ik.reload, 0.f, 1.f);
                size_t k = 0;
                while (k + 2 < std::size(keys) && keys[k + 1].t <= p) ++k;
                float u = std::clamp((p - keys[k].t) / std::max(1e-4f, keys[k + 1].t - keys[k].t), 0.f, 1.f);
                u = u * u * (3 - 2 * u);
                goal = lerp3(keys[k].p, keys[k + 1].p, u);
            }
            float3 target = lerp3(matPos(G[c]), goal, ik.supportWeight);
            float3 pole = normalize(float3{s2 == 0 ? -0.6f : 0.6f, -1.f, 0.25f}); // elbows down and out
            twoBone(sk, G, r, a, b, c, target, pole);
            globals(sk, t, r, s, G);
            ++ik.solved;
        }
    }

    // Look-at: the chest, neck and head share the turn toward the point, up to 70 degrees.
    if (ik.lookWeight > 0.001f && rig.head >= 0) {
        float3 hp = matPos(G[rig.head]);
        float3 want = normalize(inv.transformPoint(ik.lookPos) - hp);
        float3 face = normalize(normalize(matRot(G[rig.head])) * conj(rig.headRest)).rotate({0, 0, -1});
        float behind = std::clamp((want.z - 0.2f) / 0.5f, 0.f, 1.f); // past the shoulder: let go
        float w = ik.lookWeight * (1.f - behind);
        if (w > 0.001f && length(want) > 0.5f) {
            quat R = fromTo(face, want);
            struct Share { int j; float k; };
            Share shares[3] = {{rig.chest, rig.neck >= 0 ? 0.2f : 0.3f}, {rig.neck, 0.3f}, {rig.head, 0.f}};
            float used = 0;
            for (Share& sh : shares)
                if (sh.j >= 0 && sh.j != rig.head) used += sh.k;
            shares[2].k = 1.f - used;
            for (const Share& sh : shares) {
                if (sh.j < 0 || sh.k <= 0) continue;
                turn(sk, G, r, sh.j, scaled(R, sh.k * w, 70.f * kDegToRad * sh.k));
                globals(sk, t, r, s, G);
            }
            ++ik.solved;
        }
    }

    for (int i = 0; i < 2; ++i)
        if (rig.foot[i] >= 0) ik.feet[i].last = ik.world.transformPoint(matPos(G[rig.foot[i]]));
}

} // namespace kairn::ik
