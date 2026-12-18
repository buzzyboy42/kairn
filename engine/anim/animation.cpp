// Skeletal animation: clip sampling, cross-fades, locomotion blending (idle / walk / run by measured speed), and the
// joint matrices the renderer skins with. One job per batch of entities; each entity only touches its own Animator.
#include "anim/animation.h"

#include "anim/graph.h"
#include "anim/ik.h"
#include "anim/pose.h"

#include "assets/assets.h"
#include "core/jobs.h"
#include "core/log.h"
#include "physics/physics.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>
#include <unordered_map>

namespace kairn {
using namespace anim;
namespace {

AnimationStats g_stats;


// The upper body's root: the first joint (parents come first) named like a spine or chest, else -1.
int upperRoot(const SkinData& sk) {
    for (size_t j = 0; j < sk.joints.size(); ++j) {
        std::string n = sk.joints[j].name;
        std::transform(n.begin(), n.end(), n.begin(), ::tolower);
        if (n.find("spine") != std::string::npos || n.find("chest") != std::string::npos ||
            n.find("torso") != std::string::npos)
            return (int)j;
    }
    return -1;
}

// Convert a model-space adjustment into the joint's parent frame.
void rotateJoint(const SkinData& sk, Pose& pose, int root, quat rotation) {
    quat parent{0, 0, 0, 1};
    int j = root;
    while (sk.joints[j].parent >= 0) {
        j = sk.joints[j].parent;
        parent = pose.r[j] * parent;
    }
    parent = matRot(sk.joints[j].base) * parent;
    pose.r[root] = normalize(conj(parent) * rotation * parent * pose.r[root]);
}

// The upper-body layer (aiming, reloading): the joints from the spine up take `upperClip` at `upperTime`, weighted by
// an.upper, and the spine pitches by an.aimPitch degrees about the model's right axis (+X; models face -Z).
void upperLayer(Animator& an, const SkinData& sk, float dt, Pose& pose, Pose& tmp) {
    an.upper += (an.upperTarget - an.upper) * std::min(1.f, dt * 12.f);
    if (an.upper < 0.01f && an.upperTarget <= 0) {
        an.upper = 0;
        return;
    }
    int root = upperRoot(sk);
    if (root < 0) return;
    size_t n = sk.joints.size();
    std::vector<uint8_t> in(n, 0);
    for (size_t j = 0; j < n; ++j) in[j] = (int)j == root || (sk.joints[j].parent >= 0 && in[sk.joints[j].parent]);
    int c = an.upperClip.empty() ? -1 : sk.clipIndex(an.upperClip);
    if (c >= 0) {
        tmp = pose;
        sampleClip(sk.clips[c], std::clamp(an.upperTime, 0.f, sk.clips[c].duration), tmp);
        for (size_t j = 0; j < n; ++j)
            if (in[j] && (int)j != root) pose.r[j] = nlerp(pose.r[j], tmp.r[j], an.upper);
        pose.r[root] = nlerp(pose.r[root], tmp.r[root], an.upper * 0.5f); // the trunk keeps most of its motion
    }
    quat pitch = axisAngle({1, 0, 0}, std::clamp(an.aimPitch, -70.f, 70.f) * kDegToRad * an.upper);
    rotateJoint(sk, pose, root, pitch);
}

struct LocoClips {
    int idle = -1, walk = -1, run = -1;
};

// Finds the idle / walk / run clips: an exact name first, else the first clip whose name contains it.
LocoClips findLoco(const SkinData& sk) {
    auto find = [&](const char* word, const char* alt) {
        int best = -1;
        for (size_t i = 0; i < sk.clips.size(); ++i) {
            std::string n = sk.clips[i].name;
            std::transform(n.begin(), n.end(), n.begin(), ::tolower);
            if (n == word) return (int)i;
            if (best < 0 && (n.find(word) != std::string::npos || (alt && n.find(alt) != std::string::npos))) best = (int)i;
        }
        return best;
    };
    return {find("idle", nullptr), find("walk", nullptr), find("run", "jog")};
}

struct Job {
    flecs::entity e;
    Animator* an;
    const SkinData* sk;
    uint64_t serial;
    float3 pos;
    LocoClips loco;
    std::shared_ptr<const ik::Rig> rig;
    quat rot;
    std::shared_ptr<const Graph> graph; // the animation graph, when the prop names one and it loaded
    bool grounded = true;
    std::optional<float3> controllerVelocity;
};

void animate(Job& job, float dt, Pose& pose, Pose& tmp) {
    Animator& an = *job.an;
    const SkinData& sk = *job.sk;
    const AnimationDesc& d = an.override ? *an.override : an.desc;
    if (an.modelSerial != job.serial) { // new or reloaded model: clip indices are stale
        an.cur = {};
        an.target = -2;
        an.fadeLeft = 0;
        an.lastT.clear();
        an.modelSerial = job.serial;
        an.skin.clear();
        an.prevSkin.clear();
        an.error.clear();
    }
    // Horizontal speed from how the entity moved (whatever moved it: physics, scripts, AI).
    if (an.hasLastPos && dt > 0) {
        float3 dp = job.pos - an.lastPos;
        float v = std::sqrt(dp.x * dp.x + dp.z * dp.z) / dt;
        if (v < 50.f) an.moveSpeed += (v - an.moveSpeed) * std::min(1.f, dt * 8.f); // ignore teleports
    }
    // Velocity in the entity's frame and the turn rate (graph parameters forward, strafe, turn).
    float yaw = eulerFromQuat(job.rot).y;
    if (an.hasLastPos && dt > 0) {
        // A shoulder player's physics velocity is stable even on frames between fixed steps.
        float3 v = job.controllerVelocity.value_or((job.pos - an.lastPos) * (1.f / dt));
        if (length(v) < 50.f) {
            float3 fwd = job.rot.rotate({0, 0, -1}), right = job.rot.rotate({1, 0, 0});
            float k = job.controllerVelocity ? 1.f - std::exp(-18.f * dt) : std::min(1.f, dt * 8.f);
            an.moveLocal.x += (dot(v, right) - an.moveLocal.x) * k;
            an.moveLocal.y += (dot(v, fwd) - an.moveLocal.y) * k;
        }
        float dy = std::remainder(yaw - an.lastYaw, 360.f) / dt;
        if (std::abs(dy) < 2000.f) an.turnRate += (dy - an.turnRate) * std::min(1.f, dt * 8.f);
    }
    an.lastYaw = yaw;
    an.lastPos = job.pos;
    an.hasLastPos = true;

    std::string err;
    bool useGraph = !d.graph.empty() && job.graph;
    bool loco = d.locomotion || (!d.graph.empty() && !job.graph); // a graph that failed to load: walk anyway
    if (!d.graph.empty() && !job.graph) err = an.graphError;
    int target = useGraph ? -3 : loco ? -1 : sk.clipIndex(d.clip);
    if (!useGraph && !loco && target < 0) {
        std::string names;
        for (auto& c : sk.clips) names += (names.empty() ? "" : ", ") + c.name;
        err = std::format("no clip '{}' (clips: {})", d.clip, names.empty() ? "none" : names);
    }
    if (target != an.target) { // cross-fade out of last frame's pose
        if (an.target != -2 && !an.lastT.empty() && d.fade > 0) {
            an.fromT = an.lastT, an.fromR = an.lastR, an.fromS = an.lastS;
            an.fadeTotal = an.fadeLeft = d.fade;
        }
        if (target >= 0) an.cur = {target, d.speed < 0 ? sk.clips[target].duration : 0.f, 1};
        an.target = target;
        an.finished = false;
    }
    an.rootDelta = {};
    an.rootWeight = 0;
    if (!job.graph && !an.override) an.graphRun.reset(); // no graph now (or it failed to load): nothing to report
    if (useGraph) {
        if (!an.graphRun || an.graphRun->graph != job.graph) { // new graph, or the file changed
            an.graphRun = std::make_shared<GraphRun>();
            an.graphRun->graph = job.graph;
        }
        Inputs in;
        in.dt = dt * d.speed;
        in.speed = an.moveSpeed, in.forward = an.moveLocal.y, in.strafe = an.moveLocal.x, in.turn = an.turnRate;
        in.aiming = an.upper;
        in.grounded = job.grounded;
        in.params = &an.params;
        in.triggers = &an.triggers;
        in.rootJoint = job.rig->hips;
        Outputs out;
        evaluate(sk, job.serial, *an.graphRun, in, pose, out);
        an.cur = {out.clip, out.clipTime, 1};
        an.finished = out.finished;
        an.rootDelta = out.rootDelta;
        an.rootWeight = out.rootWeight;
        if (!an.graphRun->error.empty()) err = an.graphRun->error;
    } else if (loco) {
        const LocoClips& lc = job.loco;
        if (lc.walk < 0) err = "locomotion needs a clip named like \"walk\"";
        float v = an.moveSpeed;
        float tRun = lc.run >= 0 ? std::clamp((v - d.walkSpeed) / (d.runSpeed - d.walkSpeed), 0.f, 1.f) : 0.f;
        float wWalk = std::clamp(v / d.walkSpeed, 0.f, 1.f);
        float durW = lc.walk >= 0 ? sk.clips[lc.walk].duration : 1.f;
        float durR = lc.run >= 0 ? sk.clips[lc.run].duration : durW;
        float cycle = std::max(durW + (durR - durW) * tRun, 1e-3f);
        float ref = d.walkSpeed + (d.runSpeed - d.walkSpeed) * tRun;
        float rate = v < d.walkSpeed ? std::max(v / d.walkSpeed, 0.5f) : v / ref; // feet keep pace with the ground
        an.phase = std::fmod(an.phase + dt * d.speed * rate / cycle, 1.f);
        an.idleTime += dt * d.speed;
        clipPose(sk, lc.idle, lc.idle >= 0 ? wrapTime(an.idleTime, sk.clips[lc.idle].duration, true) : 0, pose);
        if (lc.walk >= 0 && wWalk > 0) {
            clipPose(sk, lc.walk, an.phase * durW, tmp);
            if (tRun > 0) {
                thread_local Pose run;
                clipPose(sk, lc.run, an.phase * durR, run);
                blendInto(tmp, run, tRun);
            }
            blendInto(pose, tmp, lc.idle >= 0 ? wWalk : 1.f);
        }
        // Report the dominant clip (anim.state).
        if (lc.idle >= 0 && wWalk < 0.5f) an.cur = {lc.idle, wrapTime(an.idleTime, sk.clips[lc.idle].duration, true), 1};
        else if (lc.run >= 0 && tRun >= 0.5f) an.cur = {lc.run, an.phase * durR, 1};
        else an.cur = {lc.walk, an.phase * durW, 1};
    } else if (target >= 0) {
        float dur = sk.clips[target].duration;
        float t = an.cur.time + dt * d.speed;
        if (!d.loop && (t >= dur || t < 0)) an.finished = true;
        an.cur.time = wrapTime(t, dur, d.loop);
        clipPose(sk, target, an.cur.time, pose);
    } else {
        pose.rest(sk);
    }
    if (an.fadeLeft > 0 && an.fromT.size() == pose.t.size()) {
        an.fadeLeft = std::max(0.f, an.fadeLeft - dt);
        float w = an.fadeLeft / std::max(an.fadeTotal, 1e-4f);
        w = w * w * (3 - 2 * w); // smoothstep: no velocity jump at either end
        tmp.t = an.fromT, tmp.r = an.fromR, tmp.s = an.fromS;
        blendInto(pose, tmp, w);
    }
    upperLayer(an, sk, dt, pose, tmp);
    an.lastT = pose.t, an.lastR = pose.r, an.lastS = pose.s; // before IK: cross-fades start from the clip pose
    an.error = err;

    // Bank into running turns without rolling the camera or biasing the next cross-fade.
    if (job.controllerVelocity && job.rig->chest >= 0) {
        float run = std::clamp((an.moveLocal.y - 2.f) / 4.f, 0.f, 1.f);
        float bank = std::clamp(an.turnRate / 180.f, -1.f, 1.f) * run * 10.f * kDegToRad;
        if (std::abs(bank) > 0.0001f) rotateJoint(sk, pose, job.rig->chest, axisAngle({0, 0, 1}, bank));
    }

    // IK, then the model-space joint transforms times the inverse bind: the skinning matrices.
    size_t n = sk.joints.size();
    thread_local std::vector<float4x4> global;
    ik::apply(sk, *job.rig, an, dt, pose.t, pose.r, pose.s, global);
    an.prevSkin.swap(an.skin);
    an.skin.resize(n);
    for (size_t j = 0; j < n; ++j) an.skin[j] = global[j] * sk.joints[j].inverseBind;
    if (an.prevSkin.size() != n) an.prevSkin = an.skin;
}

} // namespace

namespace animation {

const AnimationStats& stats() { return g_stats; }

bool sampleGlobalPose(const SkinData& sk, const std::string& clip, float time, std::vector<float4x4>& global) {
    int c = sk.clipIndex(clip);
    if (c < 0) return false;
    Pose p;
    clipPose(sk, c, wrapTime(time, sk.clips[c].duration, false), p);
    size_t n = sk.joints.size();
    global.resize(n);
    for (size_t j = 0; j < n; ++j) {
        const Joint& J = sk.joints[j];
        float4x4 local = trs(p.t[j], p.r[j], p.s[j]);
        global[j] = (J.parent >= 0 ? global[J.parent] : J.base) * local;
    }
    return true;
}

void update(World& world, Assets& assets, Physics& physics, float dt) {
    auto start = std::chrono::steady_clock::now();
    world.ecs().each([&](Animator& an) { // triggers nobody used expire
        for (auto it = an.triggers.begin(); it != an.triggers.end();)
            it = (it->second -= dt) <= 0 ? an.triggers.erase(it) : std::next(it);
    });
    flecs::entity cam = world.activeCamera();
    const Transform* camT = cam ? cam.try_get<Transform>() : nullptr;
    ik::prepare(world, physics, camT ? camT->pos : float3{});
    static std::unordered_map<uint64_t, LocoClips> locoCache; // per model serial
    std::vector<Job> jobs;
    world.ecs().each([&](flecs::entity e, Animator& an, const ModelRef& m, const Transform& t) {
        if (e.has<Vehicle>()) return; // engine/vehicle poses its wheels
        if (e.has<Ragdolled>()) return; // engine/anim/ragdoll.cpp poses it from physics
        const Model* model = assets.model(m.path);
        if (!model || !model->skin || model->skin->joints.empty()) {
            std::string err = model && model->error.empty() ? "model has no skeleton or animation clips (remove the animation prop, or export the model with an armature)" : "";
            if (!err.empty() && an.error != err) log::write(log::Level::Warn, "anim", err, e.name().c_str());
            an.error = err;
            an.skin.clear();
            an.skinData.reset();
            return;
        }
        auto it = locoCache.find(model->serial);
        if (it == locoCache.end()) it = locoCache.emplace(model->serial, findLoco(*model->skin)).first;
        an.skinData = model->skin;
        Job job{e, &an, model->skin.get(), model->serial, t.pos, it->second, ik::rigFor(*model->skin, model->serial), t.rot};
        if (!an.desc.graph.empty() && !an.override) {
            std::string err;
            job.graph = anim::load(an.desc.graph, err);
            an.graphError = err;
            if (const auto* ch = e.try_get<Character>(); ch && !e.has<Simplified>()) {
                auto state = physics.character(e.id());
                job.grounded = state.grounded;
                if (ch->player && ch->shoulder) job.controllerVelocity = state.velocity;
            }
        }
        jobs.push_back(std::move(job));
    });
    std::vector<std::string> before(jobs.size());
    for (size_t i = 0; i < jobs.size(); ++i) before[i] = jobs[i].an->error;
    jobs::parallelFor(jobs.size(), [&](size_t i) {
        thread_local Pose pose, tmp;
        animate(jobs[i], dt, pose, tmp);
    }, 8);
    // Root motion: characters move at the clip's speed in the next physics step; other entities move now.
    for (Job& j : jobs) {
        Animator& an = *j.an;
        if (an.rootWeight <= 0.001f || dt <= 0) continue;
        const Transform& t = j.e.get<Transform>();
        float3 d = t.rot.rotate(an.rootDelta * t.scale.x);
        if (j.e.has<Character>()) physics.rootMotion(j.e.id(), d * (1.f / dt), 0.f);
        else j.e.get_mut<Transform>().pos = t.pos + d;
    }
    uint32_t joints = 0, solved = 0;
    for (size_t i = 0; i < jobs.size(); ++i) {
        joints += (uint32_t)jobs[i].an->skin.size();
        solved += jobs[i].an->ik.solved;
        if (!jobs[i].an->error.empty() && jobs[i].an->error != before[i])
            log::write(log::Level::Warn, "anim",
                       jobs[i].an->error + (jobs[i].an->error.find(".json:") != std::string::npos ? " (fix the graph file)"
                                                                                                : " (fix the animation prop)"),
                       jobs[i].e.name().c_str());
    }
    g_stats.animated = (uint32_t)jobs.size();
    g_stats.joints = joints;
    g_stats.ik = solved;
    g_stats.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

} // namespace animation
} // namespace kairn
