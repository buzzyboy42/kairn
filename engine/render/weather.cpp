// Clouds, volumetric fog and rain: the renderer's side of the weather (the state lives in Environment, world.cpp).
// Shaders: clouds_common.slang + clouds.slang (clouds and their shadow), fog.slang (volumetric fog), rain.slang;
// the sky pass and panorama (atmosphere.slang) put the clouds in the sky. See docs/lighting.md.
#include "render/renderer.h"

#include "assets/assets.h"
#include "core/log.h"
#include "render/cloud_noise.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

namespace kairn {

using rhi::Format;
using rhi::TextureHandle;

namespace {
enum CloudPipe { kCloudShadow, kCloudTrace, kCloudResolve };
enum FogPipe { kFogTrace, kFogResolve };
constexpr uint32_t kCloudShadowSize = 256;
constexpr float kCloudShadowRange = 16000.f; // meters covered by the cloud shadow map
constexpr float kFogRange = 160.f;           // meters of volumetric fog (beyond: analytic)
constexpr uint32_t kMaxRainDrops = 30000;
constexpr float kRainBox = 40.f; // meters: rain falls in a box this size around the camera
constexpr int kFogOffsets[4][2] = {{0, 0}, {1, 1}, {1, 0}, {0, 1}};

struct FogPassConstants {
    float4 size, params, offset;
};
struct RainPassConstants {
    float4 box, params;
    float4x4 occViewProj; // the rain occlusion map's projection (depth = height)
};
} // namespace

void Renderer::weatherInit() {
    auto start = std::chrono::steady_clock::now();
    CloudNoise n = generateCloudNoise();
    auto vol = [&](int s, const std::vector<uint8_t>& data, const char* label) {
        TextureHandle h = device_->createTexture({.width = (uint32_t)s, .height = (uint32_t)s, .depth = (uint32_t)s,
                                                  .format = Format::RGBA8_UNORM, .label = label});
        device_->uploadTexture(h, data.data());
        return h;
    };
    cloudShape_ = vol(CloudNoise::kShape, n.shape, "cloud shape noise");
    cloudDetail_ = vol(CloudNoise::kDetail, n.detail, "cloud detail noise");
    rainOcclusion_ = device_->createTexture({.width = kRainOccSize, .height = kRainOccSize, .format = Format::D32_FLOAT,
                                             .renderTarget = true, .label = "rain occlusion"});
    cloudShadow_ = device_->createTexture({.width = kCloudShadowSize, .height = kCloudShadowSize, .format = Format::R16_FLOAT,
                                           .renderTarget = true, .label = "cloud shadow"});
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    log::info("render", "cloud noise generated in {:.0f} ms", ms);
}

void Renderer::weatherDestroy() {
    destroySet(cloudSet_);
    destroySet(fogSet_);
    destroySet(rainSet_);
    for (auto h : {cloudShape_, cloudDetail_, cloudShadow_, rainOcclusion_})
        if (h) device_->destroyTexture(h);
    cloudShape_ = cloudDetail_ = cloudShadow_ = rainOcclusion_ = {};
}

bool Renderer::weatherShaders(std::vector<std::string>& failed) {
    auto pipe = [](const char* label, const char* vs, const char* fs, Format color) {
        rhi::GraphicsPipelineDesc d;
        d.label = label;
        d.vertexEntry = vs;
        d.fragmentEntry = fs;
        d.colorFormat = color;
        d.depthWrite = false;
        return d;
    };
    const Format hdr = Format::RGBA16_FLOAT;
    bool ok = true;
    if (!loadSet("clouds.slang", cloudSet_,
                 {pipe("cloud shadow", "vsCloudFullscreen", "fsCloudShadow", Format::R16_FLOAT),
                  pipe("clouds", "vsCloudFullscreen", "fsClouds", hdr),
                  pipe("cloud resolve", "vsCloudFullscreen", "fsCloudResolve", hdr)})) {
        failed.push_back("clouds.slang");
        ok = false;
    }
    rhi::GraphicsPipelineDesc resolve = pipe("fog resolve", "vsFogFullscreen", "fsFogResolve", hdr);
    resolve.colorFormat1 = hdr; // the history (blending applies to target 0 only)
    resolve.blend = rhi::GraphicsPipelineDesc::Blend::Premultiplied;
    if (!loadSet("fog.slang", fogSet_, {pipe("fog trace", "vsFogFullscreen", "fsFogTrace", hdr), resolve})) {
        failed.push_back("fog.slang");
        ok = false;
    }
    rhi::GraphicsPipelineDesc rain = pipe("rain", "vsRain", "fsRain", hdr);
    rain.depthFormat = Format::D32_FLOAT;
    rain.depthCompare = rhi::CompareOp::Greater; // reverse-Z: only drops in front of the scene
    rain.blend = rhi::GraphicsPipelineDesc::Blend::Alpha;
    if (!loadSet("rain.slang", rainSet_, {rain})) {
        failed.push_back("rain.slang");
        ok = false;
    }
    return ok;
}

void Renderer::weatherConstants(FrameConstants& fc, const Environment& env, const View& view, float dt, DebugView debug) {
    bool raw = fc.debug.y > 0.5f;
    bool cloudsOn = settings_.clouds && !raw && env.clouds > 0.001f && cloudShadow_;
    cloudDriftX_ += (double)env.wind.x * dt * 3.0; // winds aloft are faster than at the ground
    cloudDriftZ_ += (double)env.wind.y * dt * 3.0;
    fc.weather = {env.clouds, env.rain, env.wetness, env.lightning};
    fc.clouds = {env.cloudBase, env.cloudThickness, (float)std::fmod(cloudDriftX_, 1.0e6), (float)std::fmod(cloudDriftZ_, 1.0e6)};
    // The cloud shadow map follows the camera in whole texels (so it does not shimmer as the camera moves).
    float texel = kCloudShadowRange / kCloudShadowSize;
    float cx = std::floor(view.pos.x / texel) * texel, cz = std::floor(view.pos.z / texel) * texel;
    fc.cloudShadow = {cx - kCloudShadowRange * 0.5f, cz - kCloudShadowRange * 0.5f, kCloudShadowRange, cloudsOn ? 1.f : 0.f};
    bool fogOn = settings_.volumetricFog && !raw && env.fogVisibility > 0 && !fogSet_.handles.empty() &&
                 debug != DebugView::Wireframe;
    fc.volFog = {fogOn ? std::min(kFogRange, std::max(env.shadowDistance, 60.f)) : 0.f, 0.6f, env.wind.x, env.wind.y};
}

TextureHandle Renderer::cloudShadowTexture() const { return cloudShadow_ ? cloudShadow_ : assets_->white(); }

// Bindings shared by passes that include clouds_common.slang: the noise volumes (textures 6-7) and sampler 2.
void Renderer::bindCloudNoise(rhi::CommandList* cmd) {
    cmd->setTexture(6, cloudShape_ ? cloudShape_ : assets_->white());
    cmd->setTexture(7, cloudDetail_ ? cloudDetail_ : assets_->white());
    cmd->setSampler(2, assets_->sampler());
}

void Renderer::cloudPasses(rhi::CommandList* cmd, const FrameConstants& fc, Targets& t, bool cut) {
    if (fc.cloudShadow.w < 0.5f || cloudSet_.handles.empty()) {
        t.cloudValid = false;
        return;
    }
    auto pass = [&](rhi::PipelineHandle p, TextureHandle target, std::initializer_list<std::pair<uint32_t, TextureHandle>> in,
                    const void* pc, size_t pcSize) {
        rhi::RenderPassDesc rp;
        rp.color = target;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(p);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        bindCloudNoise(cmd);
        if (pc) cmd->setData(1, pc, pcSize);
        for (auto& [slot, tex] : in) cmd->setTexture(slot, tex);
        cmd->draw(3);
        cmd->endRenderPass();
    };
    pass(cloudSet_[kCloudShadow], cloudShadow_, {}, nullptr, 0);
    uint32_t cw = std::max(1u, (t.inW + 3) / 4), ch = std::max(1u, (t.inH + 3) / 4);
    int prev = t.cloudCur;
    t.cloudCur = 1 - t.cloudCur;
    PassConstants pc{{(float)cw, (float)ch, 1.f / cw, 1.f / ch}, {(float)(frameIndex_ % 65536), (cut || !t.cloudValid) ? 1.f : 0.f, 0, 0}};
    pass(cloudSet_[kCloudTrace], t.cloudTrace, {}, &pc, sizeof pc);
    pass(cloudSet_[kCloudResolve], t.cloudHistory[t.cloudCur], {{8, t.cloudTrace}, {9, t.cloudHistory[prev]}}, &pc, sizeof pc);
    t.cloudValid = true;
}

TextureHandle Renderer::cloudsTexture(const Targets& t) const {
    return t.cloudValid ? t.cloudHistory[t.cloudCur] : assets_->white();
}

void Renderer::fogPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t, bool cut) {
    if (fc.volFog.x <= 0.f) {
        t.fogValid = false;
        return;
    }
    uint32_t tw = (t.inW + 1) / 2, th = (t.inH + 1) / 2;
    const int* off = kFogOffsets[frameIndex_ % 4];
    int prev = t.fogCur;
    t.fogCur = 1 - t.fogCur;
    FogPassConstants fp{{(float)tw, (float)th, (float)t.inW, (float)t.inH},
                        {(float)(frameIndex_ % 65536), (cut || !t.fogValid) ? 1.f : 0.f, 0, 0},
                        {(float)off[0], (float)off[1], 0, 0}};
    auto pass = [&](rhi::PipelineHandle p, TextureHandle target, TextureHandle target1) {
        rhi::RenderPassDesc rp;
        rp.color = target;
        rp.color1 = target1;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(p);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        bindCloudNoise(cmd);
        cmd->setSampler(3, shadowCmp_);
        cmd->setData(1, &fp, sizeof fp);
        cmd->setTexture(8, t.depth);
        cmd->setTexture(9, plan.stats.shadows ? shadowAtlas_ : assets_->white());
        cmd->setTexture(10, cloudShadowTexture());
        cmd->setTexture(11, target.id == t.fogTrace.id ? assets_->white() : t.fogTrace);
        cmd->setTexture(12, t.fogHistory[prev]);
        cmd->setTexture(13, t.motion);
        cmd->setTexture(14, assets_->white());
        cmd->draw(3);
        cmd->endRenderPass();
    };
    pass(fogSet_[kFogTrace], t.fogTrace, {});
    cmd->mark("fog trace");
    pass(fogSet_[kFogResolve], t.hdr, t.fogHistory[t.fogCur]);
    t.fogValid = true;
}

// The highest surface above each spot around the camera (roofs, awnings, trees), drawn top-down with the shadow
// pipeline. Rain drops below it are hidden, so it doesn't rain indoors or under cover.
void Renderer::rainOcclusionPass(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan) {
    if (!rainOcclusion_ || meshSet_.handles.empty()) return;
    rainCovers_ = (uint32_t)plan.rainCasters.size();
    FrameConstants oc = fc;
    oc.cascadeViewProj[0] = plan.rainOccViewProj;
    rhi::RenderPassDesc rp;
    rp.depth = rainOcclusion_;
    rp.storeDepth = true;
    rp.clearDepth = 0.0f; // nothing above: every drop falls
    cmd->beginRenderPass(rp);
    cmd->setData(0, &oc, sizeof oc);
    cmd->setSampler(2, assets_->sampler());
    cmd->setDepthBias(0, 0, 0);
    drawRuns(cmd, plan, plan.rainCasters, true, [](const DrawItem&, DrawConstants& dc) { dc.extra.y = 0; },
             [&](const DrawItem& it) { cmd->setPipeline(it.cutout ? meshSet_[kShadowCutout] : meshSet_[kShadow]); });
    cmd->endRenderPass();
}

void Renderer::rainPass(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, const Environment& env,
                        Targets& t, float time) {
    if (env.rain <= 0.01f || !settings_.rain || rainSet_.handles.empty() || fc.debug.y > 0.5f) return;
    uint32_t drops = (uint32_t)(kMaxRainDrops * std::clamp(env.rain, 0.f, 1.f));
    // Streaks: 0.04 s of fall (the motion blur of an eye or camera), 5 mm wide.
    RainPassConstants rc{{kRainBox, 0.04f, 0.12f + 0.16f * env.rain, (float)drops},
                         {std::fmod(time, 10000.f), 9.0f, (float)kRainOccSize, 0.005f},
                         plan.rainOccViewProj};
    rhi::RenderPassDesc rp;
    rp.color = t.hdr;
    rp.depth = t.depth;
    rp.clear = false;
    rp.storeDepth = true;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(rainSet_[0]);
    cmd->setCullMode(rhi::CullMode::None);
    bindCommon(cmd, fc, t);
    cmd->setData(1, &rc, sizeof rc);
    cmd->setVertexTexture(6, rainOcclusion_ ? rainOcclusion_ : assets_->white());
    cmd->draw(6, drops);
    cmd->endRenderPass();
}

std::string Renderer::weatherStatus(const Environment& env) const {
    std::string s = std::format("weather {} | clouds {:.2f}, rain {:.2f}, wet {:.2f}", env.weather, env.clouds, env.rain,
                                env.wetness);
    if (env.fogVisibility > 0) s += std::format(", fog {:.0f} m", env.fogVisibility);
    if (env.rain > 0.01f) s += std::format(", rain cover {} objects", rainCovers_);
    s += std::format(" | volumetric clouds {}, fog {}", settings_.clouds ? "on" : "off",
                     !settings_.volumetricFog ? "off" : env.fogVisibility > 0 ? "on" : "on (no fog now)");
    return s;
}

} // namespace kairn
