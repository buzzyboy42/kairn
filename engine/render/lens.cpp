// Lens effects (shaders/lens.slang, docs/lighting.md "Depth of field and motion blur"): run on the upscaled HDR image,
// before exposure and bloom, so bright out-of-focus points and streaks bloom like the real thing.
//   Depth of field: a thin lens with a 36x24 mm sensor. The focal length follows the field of view, the aperture is
//   the camera's f-number, the focus a distance or autofocus (the screen centre, eased). Half resolution gather.
//   Motion blur: the motion vectors (the same ones TAA uses) times the shutter, gathered along each tile's longest
//   vector with depth-aware weights, so moving things smear over what is behind them and not the other way round.
#include "render/renderer.h"

#include <cmath>

namespace kairn {

using rhi::Format;
using rhi::TextureHandle;

namespace {
enum LensPipe {
    kFocus, kDofDown, kDofTiles, kDofBlur, kDofFilter, kDofComposite, kMbTilesX, kMbTiles, kMbNeighbor, kMbGather,
    kMbComposite
};
struct LensConstants {
    float4 dof, view, mb, misc;
};
} // namespace

void Renderer::fullscreenPass(rhi::CommandList* cmd, rhi::PipelineHandle p, TextureHandle target, const FrameConstants& fc,
                              const Targets& t, const void* data, size_t size,
                              std::initializer_list<std::pair<uint32_t, TextureHandle>> inputs) {
    if (!p) return;
    rhi::RenderPassDesc rp;
    rp.color = target;
    rp.clear = false;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(p);
    cmd->setCullMode(rhi::CullMode::None);
    bindCommon(cmd, fc, t, target);
    if (data) cmd->setData(1, data, size);
    for (auto& [slot, tex] : inputs) cmd->setTexture(slot, tex);
    cmd->draw(3);
    cmd->endRenderPass();
}

void Renderer::createLensTargets(Targets& t) {
    auto rt = [&](uint32_t w, uint32_t h, Format f, const char* label) {
        return device_->createTexture({.width = std::max(w, 1u), .height = std::max(h, 1u), .format = f,
                                       .renderTarget = true, .label = label});
    };
    if (!t.focus[0]) {
        float none = 0;
        for (auto& f : t.focus) {
            f = rt(1, 1, Format::R32_FLOAT, "focus");
            device_->uploadTexture(f, &none);
        }
    }
    t.lens[0] = rt(t.w, t.h, Format::RGBA16_FLOAT, "depth of field");
    t.lens[1] = rt(t.w, t.h, Format::RGBA16_FLOAT, "motion blur");
    // Half the output, but never more than 540 rows: the cost stays that of 1080p at higher resolutions.
    float ds = std::min(0.5f, 540.f / std::max(t.h, 1u));
    uint32_t hw = std::max(1u, (uint32_t)std::lround(t.w * ds)), hh = std::max(1u, (uint32_t)std::lround(t.h * ds));
    t.dofW = hw, t.dofH = hh;
    t.dofHalf = rt(hw, hh, Format::RGBA16_FLOAT, "dof half");
    t.dofBlur = rt(hw, hh, Format::RGBA16_FLOAT, "dof blur");
    t.dofTiles = rt((hw + 7) / 8, (hh + 7) / 8, Format::RG16_FLOAT, "dof tiles");
    // The longest blur (radius) is 2.5% of the height; tiles are that size, so a 3x3 neighbourhood covers it.
    t.mbTile = std::max(8u, (uint32_t)std::lround(t.h * 0.025f));
    t.mbRows = rt((t.w + t.mbTile - 1) / t.mbTile, t.inH, Format::RG16_FLOAT, "motion tile rows");
    t.mbTiles = rt((t.w + t.mbTile - 1) / t.mbTile, (t.h + t.mbTile - 1) / t.mbTile, Format::RG16_FLOAT, "motion tiles");
    t.mbNeighbor = rt((t.w + t.mbTile - 1) / t.mbTile, (t.h + t.mbTile - 1) / t.mbTile, Format::RG16_FLOAT,
                      "motion neighbours");
}

TextureHandle Renderer::lensPasses(rhi::CommandList* cmd, const FrameConstants& fc, const View& view, Targets& t,
                                   TextureHandle scene, bool cut, bool instant, float dt) {
    if (lensSet_.handles.empty() || fc.debug.x != 0 || !t.lens[0]) return scene;
    bool dof = settings_.dof && view.aperture > 0;
    bool mb = settings_.motionBlur > 0 && !cut;
    if (!dof && !mb) return scene;

    LensConstants lc{};
    float focal = 0.012f / std::tan(view.fovY * 0.5f); // 24 mm tall sensor
    float opening = view.aperture > 0 ? focal / view.aperture : 0;
    // The thin lens gives the circle's diameter; the shader works in radii.
    lc.dof = {0.5f * opening * focal / 0.024f * t.h, focal, std::max(4.f, t.h * 0.03f), view.focus};
    lc.view = {view.nearZ, (float)t.w, (float)t.h, instant ? 1.f : 1.f - std::exp(-dt * 6.f)};
    lc.mb = {(float)t.inW, (float)t.inH, settings_.motionBlur, (float)t.mbTile};
    lc.misc = {(float)t.mbTile, (float)(frameIndex_ % 64), (float)t.dofW, (float)t.dofH};
    auto pass = [&](LensPipe p, TextureHandle target, std::initializer_list<std::pair<uint32_t, TextureHandle>> in) {
        fullscreenPass(cmd, lensSet_[p], target, fc, t, &lc, sizeof lc, in);
    };

    TextureHandle out = scene;
    if (dof) {
        TextureHandle focus = t.focus[t.current], prevFocus = t.focus[1 - t.current];
        pass(kFocus, focus, {{6, prevFocus}, {10, t.depth}});
        pass(kDofDown, t.dofHalf, {{6, scene}, {8, focus}, {10, t.depth}});
        pass(kDofTiles, t.dofTiles, {{6, t.dofHalf}});
        pass(kDofBlur, t.dofBlur, {{6, t.dofHalf}, {7, t.dofTiles}});
        pass(kDofFilter, t.dofHalf, {{6, t.dofBlur}}); // (the downsampled image isn't needed any more)
        pass(kDofComposite, t.lens[0], {{6, scene}, {7, t.dofHalf}, {8, focus}, {10, t.depth}});
        out = t.lens[0];
        cmd->mark("depth of field");
    }
    if (mb) {
        pass(kMbTilesX, t.mbRows, {{9, t.motion}});
        pass(kMbTiles, t.mbTiles, {{6, t.mbRows}});
        pass(kMbNeighbor, t.mbNeighbor, {{6, t.mbTiles}});
        // At the depth of field's resolution (it is done with dofBlur by now), then over the sharp image.
        pass(kMbGather, t.dofBlur, {{6, out}, {7, t.mbNeighbor}, {9, t.motion}, {10, t.depth}});
        pass(kMbComposite, t.lens[1], {{6, out}, {7, t.dofBlur}});
        out = t.lens[1];
        cmd->mark("motion blur");
    }
    return out;
}

void Renderer::markMotion(World& world) {
    View v = cameraView(world, 2.f, 1080); // wide: things just outside a 16:9 frame are remembered too
    FramePlan plan = prepare(world, v);
    mark_.models.clear();
    for (uint32_t i : plan.visible) mark_.models[plan.items[i].key] = plan.items[i].constants.model;
    mark_.view = v.view;
    mark_.fovY = v.fovY;
    mark_.nearZ = v.nearZ;
    mark_.pos = v.pos;
    mark_.forward = v.forward;
    mark_.tick = world.simTicks;
    mark_.valid = true;
}

} // namespace kairn
