// Reflections on smooth surfaces (M4b). The scene pass marks them and writes their surface and weight; then:
//   trace    half resolution, one ray per pixel (hardware ray tracing through the GI scene, or a screen-space march)
//   resolve  scene resolution: depth/normal-aware filter of the rays + accumulation over frames
//   composite  adds weight x reflection to the HDR scene, before temporal upscaling
// Shaders: reflect_common.slang, reflect.slang, reflect_rt.slang. See docs/lighting.md.
#include "render/renderer.h"

#include "assets/assets.h"

#include <format>

namespace kairn {

namespace {
enum ReflPipe { kReflTraceScreen, kReflResolve, kReflComposite };
constexpr float kReflScreenMarch = 60.f;                   // m, screen-space ray length
constexpr int kReflOffsets[4][2] = {{0, 0}, {1, 1}, {1, 0}, {0, 1}};
} // namespace

ReflMode Renderer::reflectMode(DebugView debug) const {
    if (settings_.reflections == ReflMode::Off || reflSet_.handles.empty()) return ReflMode::Off;
    if (debug != DebugView::Lit && debug != DebugView::Lighting && debug != DebugView::Reflections) return ReflMode::Off;
    bool hw = gi_.active && gi_.hardware && !reflRtSet_.handles.empty();
    if (settings_.reflections == ReflMode::Screen) return ReflMode::Screen;
    return hw ? ReflMode::Hardware : ReflMode::Screen;
}

std::string Renderer::reflStatus() const {
    std::string note;
    if (settings_.reflections == ReflMode::Hardware && reflMode_ == ReflMode::Screen)
        note = gi_.active && gi_.hardware ? " (ray tracing shaders failed: see logs)"
                            : " (ray traced reflections need gi = \"hardware\" or \"auto\" on a GPU with ray tracing)";
    switch (reflMode_) {
    case ReflMode::Hardware:
        return std::format("reflections ray traced | {}x{} rays, roughness < {:g}", reflTraceW_, reflTraceH_, kReflFadeEnd);
    case ReflMode::Screen:
        return std::format("reflections screen space{} | {}x{} rays, roughness < {:g}", note, reflTraceW_, reflTraceH_,
                           kReflFadeEnd);
    default:
        return settings_.reflections == ReflMode::Off ? "reflections off (sky only)" : "reflections off (debug view)";
    }
}

void Renderer::reflectPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t, bool cut) {
    uint32_t tw = (t.inW + 1) / 2, th = (t.inH + 1) / 2;
    reflTraceW_ = tw;
    reflTraceH_ = th;
    const int* off = kReflOffsets[frameIndex_ % 4];
    int prev = t.reflCur;
    t.reflCur = 1 - t.reflCur;
    ReflConstants rc{{(float)tw, (float)th, (float)t.inW, (float)t.inH},
                     {(float)(frameIndex_ % 65536), cut || !t.reflValid ? 1.f : 0.f, kReflScreenMarch, 0},
                     {(float)off[0], (float)off[1], 0, 0}};
    auto inputs = [&](rhi::CommandList* c) {
        c->setData(1, &rc, sizeof rc);
        c->setTexture(6, t.depth);
        c->setTexture(7, t.reflSurface);
        c->setTexture(8, t.reflWeight);
        c->setTexture(9, t.hdr);
        c->setTexture(10, t.reflTrace);
        c->setTexture(11, t.reflHistory[prev]);
        c->setTexture(12, t.motion);
        c->setTexture(13, t.reflHistory[t.reflCur]);
    };
    auto pass = [&](rhi::PipelineHandle p, rhi::TextureHandle target, bool rtBindings) {
        rhi::RenderPassDesc rp;
        rp.color = target;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(p);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        inputs(cmd);
        // A texture is never read in the pass that writes it.
        if (target.id == t.reflTrace.id) cmd->setTexture(10, assets_->white());
        if (target.id == t.reflHistory[t.reflCur].id) cmd->setTexture(13, assets_->white());
        if (target.id == t.hdr.id) cmd->setTexture(9, assets_->white());
        if (rtBindings) giBindTrace(cmd, plan, 2, 14);
        cmd->draw(3);
        cmd->endRenderPass();
    };
    bool hw = reflMode_ == ReflMode::Hardware;
    pass(hw ? reflRtSet_[0] : reflSet_[kReflTraceScreen], t.reflTrace, hw);
    cmd->mark("reflect trace");
    pass(reflSet_[kReflResolve], t.reflHistory[t.reflCur], false);
    cmd->mark("reflect resolve");
    pass(reflSet_[kReflComposite], t.hdr, false);
    t.reflValid = true;
}

} // namespace kairn
