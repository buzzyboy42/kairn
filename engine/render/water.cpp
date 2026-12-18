// Water: the renderer's side (shaders/water.slang, water_common.slang; docs/water.md). The waves are simulated in
// engine/water/water.cpp; each simulated body's cascades arrive here as one small 3D texture per frame.
#include "render/renderer.h"

#include "assets/assets.h"
#include "water/water.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace kairn {

using rhi::Format;
using rhi::TextureHandle;

namespace {
enum WaterPipe { kWaterSurface, kWaterCopy, kUnderwater };
constexpr uint32_t kPatch = 16;             // quads per patch side (patches are culled on the CPU)
constexpr uint32_t kMaxGrid = 256;          // quads per side of the camera-centred grid, at most
constexpr float kNearCell = 0.25f;          // m: the grid's finest cells (at its centre), when the budget allows
constexpr float kOceanRadius = 2500.f;      // m of real grid around the camera on an ocean
constexpr float kOceanSkirt = 40.f;         // its outer ring is pushed this many times further (the horizon)

struct WaterDraw {
    float4 grid, origin;
};
} // namespace

void Renderer::waterDestroy() {
    for (auto& g : waterGpu_)
        if (g.waves) device_->destroyTexture(g.waves);
    waterGpu_.clear();
    if (waterIndices_) device_->destroyBuffer(waterIndices_);
    waterIndices_ = {};
    destroySet(waterSet_);
}

bool Renderer::waterShaders(std::vector<std::string>& failed) {
    const Format hdr = Format::RGBA16_FLOAT, D = Format::D32_FLOAT;
    rhi::GraphicsPipelineDesc surface;
    surface.label = "water";
    surface.vertexEntry = "vsWater";
    surface.fragmentEntry = "fsWater";
    surface.colorFormat = hdr;
    surface.colorFormat1 = Format::RG16_FLOAT;
    surface.colorFormat2 = Format::RGBA16_FLOAT;
    surface.colorFormat3 = Format::RGBA8_UNORM;
    surface.depthFormat = D;
    surface.depthCompare = rhi::CompareOp::Greater;
    rhi::GraphicsPipelineDesc copy;
    copy.label = "water copy";
    copy.vertexEntry = "vsWaterFullscreen";
    copy.fragmentEntry = "fsWaterCopy";
    copy.colorFormat = hdr;
    copy.colorFormat1 = Format::R32_FLOAT;
    copy.depthWrite = false;
    rhi::GraphicsPipelineDesc under;
    under.label = "underwater";
    under.vertexEntry = "vsWaterFullscreen";
    under.fragmentEntry = "fsUnderwater";
    under.colorFormat = hdr;
    under.blend = rhi::GraphicsPipelineDesc::Blend::Premultiplied;
    under.depthWrite = false;
    if (!loadSet("water.slang", waterSet_, {surface, copy, under})) {
        failed.push_back("water.slang");
        return false;
    }
    return true;
}

void Renderer::waterConstants(FrameConstants& fc, const View& view, float time) {
    const auto& bodies = water::bodies();
    int n = (int)std::min(bodies.size(), (size_t)4);
    fc.waterInfo = {(float)n, -1.f, 0.f, time};
    for (int i = 0; i < n; ++i) {
        const water::Body& b = bodies[i];
        fc.waterRect[i] = {b.center.x, b.center.y, b.half.x, b.half.y};
        fc.waterParams[i] = {b.level, b.clarity, b.amplitude, b.ocean ? 1.f : 0.f};
        fc.waterColor[i] = {b.color.x, b.color.y, b.color.z, b.wind};
        fc.waterTiles[i] = {b.lengths[0], b.lengths[1], b.lengths[2], 0};
    }
    // Under water: below the waves right above the camera (a little margin so the near plane doesn't clip the surface).
    if (auto s = water::surface(view.pos.x, view.pos.z); s && view.pos.y < s->height - 0.05f) {
        for (int i = 0; i < n; ++i)
            if (bodies[i].entity == s->body) {
                fc.waterInfo.y = (float)i;
                fc.waterInfo.z = s->height - view.pos.y;
            }
    }
}

void Renderer::waterPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t,
                           const View& view) {
    const auto& bodies = water::bodies();
    int n = (int)fc.waterInfo.x;
    waterDrawn_ = 0;
    waterPatches_ = 0;
    if (n == 0 || !waterSet_[kWaterSurface]) return;
    if (!waterIndices_) { // one patch: (kPatch + 1)^2 vertices
        std::vector<uint32_t> idx;
        idx.reserve(kPatch * kPatch * 6);
        for (uint32_t z = 0; z < kPatch; ++z)
            for (uint32_t x = 0; x < kPatch; ++x) {
                uint32_t a = z * (kPatch + 1) + x, b = a + 1, c = a + kPatch + 1, d = c + 1;
                for (uint32_t v : {a, c, b, b, c, d}) idx.push_back(v);
            }
        waterIndices_ = device_->createBuffer({idx.size() * 4, idx.data(), "water patch"});
    }
    // Wave textures: one per drawn body, re-uploaded when its simulation stepped.
    if (waterGpu_.size() < (size_t)n) waterGpu_.resize(n);
    for (int i = 0; i < n; ++i) {
        WaterGpu& g = waterGpu_[i];
        const water::Body& b = bodies[i];
        if (!g.waves)
            g.waves = device_->createTexture({.width = water::kN, .height = water::kN, .depth = 2 * water::kCascades,
                                              .format = Format::RGBA16_FLOAT, .label = "water waves"});
        if (g.entity != b.entity || g.serial != b.serial) {
            device_->uploadTexture(g.waves, b.gpu->data(), water::kN * 8);
            g.entity = b.entity;
            g.serial = b.serial;
        }
    }
    // 1. The scene so far, to see through the surface.
    {
        rhi::RenderPassDesc rp;
        rp.color = t.waterColor;
        rp.color1 = t.waterDepth;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(waterSet_[kWaterCopy]);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        cmd->setTexture(20, t.hdr);
        cmd->setTexture(21, t.depth);
        cmd->draw(3);
        cmd->endRenderPass();
    }
    // 2. The surfaces, into the scene's targets (kept, not cleared).
    rhi::RenderPassDesc rp;
    rp.color = t.hdr;
    rp.color1 = t.motion;
    rp.color2 = t.reflSurface;
    rp.color3 = t.reflWeight;
    rp.depth = t.depth;
    rp.clear = false;
    rp.loadExtra = true;
    rp.storeDepth = true;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(waterSet_[kWaterSurface]);
    cmd->setCullMode(rhi::CullMode::None); // seen from below too
    bindCommon(cmd, fc, t);
    if (!waterSampler_)
        waterSampler_ = device_->createSampler({.filter = rhi::Filter::Linear, .address = rhi::AddressMode::Repeat, .maxAnisotropy = 1});
    cmd->setSampler(2, waterSampler_);
    cmd->setSampler(3, shadowCmp_);
    cmd->setTexture(11, plan.stats.shadows ? shadowAtlas_ : assets_->white());
    cmd->setTexture(16, cloudShadowTexture());
    giBind(cmd);
    cmd->setTexture(18, t.waterColor);
    cmd->setTexture(19, t.waterDepth);
    Frustum frustum(view.viewProj);
    std::vector<float4> visible;
    for (int i = 0; i < n; ++i) {
        const water::Body& b = bodies[i];
        // Grid centre: the camera, or the nearest point of the body when the camera is outside it; snapped to the
        // finest cell so the grid doesn't swim. Radius: reaches the far side of a lake; a fixed span on an ocean.
        float2 lo = b.center - b.half, hi = b.center + b.half;
        float2 o = {std::clamp(view.pos.x, lo.x, hi.x), std::clamp(view.pos.z, lo.y, hi.y)};
        float radius = b.ocean ? kOceanRadius
                               : std::max({std::abs(o.x - lo.x), std::abs(o.x - hi.x), std::abs(o.y - lo.y),
                                           std::abs(o.y - hi.y)});
        // Skip bodies out of sight: below the camera's far range or behind it (rough sphere test).
        float3 c = {std::clamp(view.pos.x, lo.x, hi.x), b.level, std::clamp(view.pos.z, lo.y, hi.y)};
        if (!b.ocean && length(c - view.pos) > 6000.f) continue;
        // Quads per side: enough for kNearCell at the centre, in whole patches, within the budget.
        uint32_t grid = (uint32_t)std::ceil(radius * 0.24f / kNearCell / kPatch) * kPatch;
        grid = std::clamp(grid, 2 * kPatch, kMaxGrid);
        float cell = radius * 0.12f * 2.f / grid;
        o = {std::round(o.x / cell) * cell, std::round(o.y / cell) * cell};
        float skirt = b.ocean ? kOceanSkirt : 1.f;
        // Patches in view: the warp is monotonic per axis, so a patch's corners bound it.
        visible.clear();
        uint32_t per = grid / kPatch;
        float margin = b.amplitude * 2.f + 1.f;
        auto warp = [&](float u) {
            float a = std::abs(u);
            float w = radius * (0.12f * a + 0.88f * a * a) * (a > 0.999f ? skirt : 1.f);
            return u < 0 ? -w : w;
        };
        for (uint32_t pz = 0; pz < per; ++pz)
            for (uint32_t px = 0; px < per; ++px) {
                float u0 = (float)(px * kPatch) / grid * 2 - 1, u1 = (float)((px + 1) * kPatch) / grid * 2 - 1;
                float v0 = (float)(pz * kPatch) / grid * 2 - 1, v1 = (float)((pz + 1) * kPatch) / grid * 2 - 1;
                float x0 = std::clamp(o.x + warp(u0), lo.x, hi.x), x1 = std::clamp(o.x + warp(u1), lo.x, hi.x);
                float z0 = std::clamp(o.y + warp(v0), lo.y, hi.y), z1 = std::clamp(o.y + warp(v1), lo.y, hi.y);
                if (x1 - x0 <= 0 || z1 - z0 <= 0) continue; // clamped away entirely
                float3 bc = {(x0 + x1) * 0.5f, b.level, (z0 + z1) * 0.5f};
                float3 half = {(x1 - x0) * 0.5f + margin, margin, (z1 - z0) * 0.5f + margin};
                if (frustum.visible(bc, length(half))) visible.push_back({(float)(px * kPatch), (float)(pz * kPatch), 0, 0});
            }
        if (visible.empty()) continue;
        WaterDraw wd{{(float)i, (float)grid, radius, skirt}, {o.x, o.y, (float)kPatch, 0}};
        cmd->setData(8, &wd, sizeof wd);
        cmd->setData(9, visible.data(), visible.size() * sizeof(float4));
        cmd->setVertexTexture(17, waterGpu_[i].waves);
        cmd->setTexture(17, waterGpu_[i].waves);
        cmd->drawIndexed(waterIndices_, kPatch * kPatch * 6, 0, 0, (uint32_t)visible.size());
        ++waterDrawn_;
        waterPatches_ += (uint32_t)visible.size();
    }
    cmd->endRenderPass();
}

void Renderer::underwaterPass(rhi::CommandList* cmd, const FrameConstants& fc, Targets& t) {
    if (fc.waterInfo.y < 0 || !waterSet_[kUnderwater]) return;
    rhi::RenderPassDesc rp;
    rp.color = t.hdr;
    rp.clear = false;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(waterSet_[kUnderwater]);
    cmd->setCullMode(rhi::CullMode::None);
    bindCommon(cmd, fc, t);
    cmd->setTexture(21, t.depth);
    cmd->draw(3);
    cmd->endRenderPass();
}

std::string Renderer::waterStatus() const {
    const auto& s = water::stats();
    if (s.bodies == 0) return "";
    const auto& b = water::bodies();
    std::string out = std::format("water {} {} ({} simulated, {:.2f} ms cpu), {} drawn ({} patches of {}x{} quads)",
                                  s.bodies, s.bodies == 1 ? "body" : "bodies", s.simulated, s.ms, waterDrawn_,
                                  waterPatches_, kPatch, kPatch);
    if (!b.empty()) out += std::format(" | nearest: level {:.1f}, wind {:.1f} m/s, crests {:.2f} m", b[0].level, b[0].wind, b[0].amplitude);
    return out;
}

} // namespace kairn
