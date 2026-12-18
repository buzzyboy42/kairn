// The `attach` prop (see attach.h).
#include "anim/attach.h"

#include "assets/model.h"
#include "core/log.h"
#include "world/world.h"

#include <format>
#include <unordered_set>
#include <vector>

namespace kairn::attach {

namespace {
std::unordered_set<uint64_t> g_hidden; // attachments hidden because what they ride on is
std::unordered_set<uint64_t> g_warned; // missing targets / joints already logged
} // namespace

void update(World& world) {
    struct Job {
        flecs::entity e;
        Transform t;
        bool hide = false, ok = false;
    };
    std::vector<Job> jobs;
    world.ecs().each([&](flecs::entity e, Attached& a) {
        const Transform* et = e.try_get<Transform>(); // an entity made with only "attach" gets one here
        Job job{e, et ? *et : Transform{}};
        flecs::entity to(world.ecs(), a.toId);
        if (!a.toId || !to.is_alive()) {
            to = world.find(a.to);
            a.toId = to ? to.id() : 0;
            a.jointIndex = -2;
        }
        if (!to || to == e) {
            if (g_warned.insert(e.id()).second)
                log::write(log::Level::Warn, "attach",
                           std::format("attach: no entity '{}' to ride on (hint: check \"attach\": {{\"to\": ...}})", a.to),
                           e.name() ? e.name().c_str() : "");
            return;
        }
        const Transform& tt = to.get<Transform>();
        float3 basePos = tt.pos;
        quat baseRot = tt.rot;
        const Animator* an = to.try_get<Animator>();
        if (!a.joint.empty()) {
            if (an && an->skinData && (a.jointIndex == -2 || a.serial != an->modelSerial)) {
                a.jointIndex = -1;
                a.serial = an->modelSerial;
                for (size_t j = 0; j < an->skinData->joints.size(); ++j)
                    if (an->skinData->joints[j].name == a.joint) a.jointIndex = (int)j;
                if (a.jointIndex < 0 && g_warned.insert(e.id()).second) {
                    std::string names;
                    for (auto& J : an->skinData->joints) names += (names.empty() ? "" : ", ") + J.name;
                    log::write(log::Level::Warn, "attach",
                               std::format("attach: '{}' has no joint '{}' (joints: {})", a.to, a.joint, names),
                               e.name() ? e.name().c_str() : "");
                }
            }
            if (an && an->skinData && a.jointIndex >= 0 && an->skin.size() == an->skinData->joints.size()) {
                const Joint& J = an->skinData->joints[a.jointIndex];
                float4x4 W = trs(tt.pos, tt.rot, tt.scale) * an->skin[a.jointIndex] * inverse(J.inverseBind);
                basePos = matPos(W);
                baseRot = matRot(W);
            }
        }
        job.t.pos = basePos + baseRot.rotate(a.pos);
        job.t.rot = normalize(baseRot * a.rot);
        job.hide = to.has<Hidden>();
        job.ok = true;
        jobs.push_back(job);
    });
    for (Job& j : jobs) { // outside the iteration: set / add / remove move entities between tables
        j.e.set<Transform>(j.t);
        bool hidden = j.e.has<Hidden>();
        if (j.hide && !hidden) {
            j.e.add<Hidden>();
            g_hidden.insert(j.e.id());
        } else if (!j.hide && hidden && g_hidden.erase(j.e.id())) {
            j.e.remove<Hidden>();
        }
    }
}

} // namespace kairn::attach
