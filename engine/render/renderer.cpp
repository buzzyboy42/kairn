#include "render/renderer.h"

#include "assets/assets.h"
#include "core/jobs.h"
#include "core/log.h"
#include "world/world.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace kairn {

using rhi::Format;
using rhi::GraphicsPipelineDesc;
using rhi::TextureHandle;

namespace {

// Pipeline indices within each shader file's set.
constexpr float kMinDrawPx = 6.f;    // objects smaller than this on screen (diameter) are not drawn
constexpr float kMinShadowPx = 24.f; // ... and below this they cast no shadow

enum AtmoPipe { kTransmittance, kMultiScatter, kSkyView, kPanorama, kIrradiance, kSky };
enum PostPipe { kLuminance, kExposure, kBloomDown, kBloomUp, kTonemap, kTaa };

constexpr uint32_t kTransmittanceW = 256, kTransmittanceH = 64;
constexpr uint32_t kMultiScatterSize = 32;
constexpr uint32_t kSkyViewW = 192, kSkyViewH = 108;
constexpr uint32_t kPanoramaW = 256, kPanoramaH = 128;
constexpr uint32_t kIrradianceW = 32, kIrradianceH = 16;
constexpr uint32_t kLumW = 256, kLumH = 128;
constexpr uint32_t kBloomLevels = 6;

// Physical constants (photometric). See "Light units" in docs/scene.md.
constexpr float kSunIlluminance = 120000.f; // lux above the atmosphere (tinted by Rayleigh/ozone on the way down)
constexpr float kMoonIlluminance = 0.25f;   // lux, full moon
constexpr float kSunAngularRadius = 0.004675f, kMoonAngularRadius = 0.0045f;
constexpr float kNightSkyLuminance = 0.0015f; // cd/m^2, airglow + starlight
constexpr float kEmissiveNits = 1000.f;      // cd/m^2 per unit of material emissive
constexpr float kInitialEv = 12.f;

float exposureFromEv(float ev) { return 1.f / (1.2f * std::exp2(ev)); }

float halton(uint32_t i, uint32_t base) {
    float f = 1, r = 0;
    while (i > 0) {
        f /= base;
        r += f * (i % base);
        i /= base;
    }
    return r;
}

const char* kDebugViewNames[] = {"lit", "albedo", "normals", "material", "lighting", "shadows", "lod", "wireframe", "gi",
                                 "reflections"};
const char* kGiModeNames[] = {"auto", "hardware", "software", "off"};
const char* kReflModeNames[] = {"auto", "hardware", "screen", "off"};
static_assert(std::size(kDebugViewNames) == (size_t)DebugView::Count);

// Turn slangc output into one compact log line per diagnostic with a "file:line:col" location.
// Handles the classic "file(line): error N: msg" format and the newer multi-line format:
//   error[E30015]: undefined identifier
//     --> /path/file.slang:53:49
//      |  ^^^^^ undefined identifier 'edgee'.
//   note: did you mean 'edge'?
void logDiagnostics(const std::string& diag, bool isError) {
    static const std::regex classic(R"(^(.*?)\((\d+)\): (.*)$)");
    static const std::regex header(R"(^(error|warning)(\[\w+\])?: (.*)$)");
    static const std::regex loc(R"(^\s*-->\s*(.*):(\d+):(\d+)\s*$)");
    static const std::regex caret(R"(^\s*\|\s*\^+\s*(.+)$)");
    static const std::regex note(R"(^note: (.*)$)");

    struct Diag { log::Level level; std::string msg, where; };
    std::vector<Diag> out;
    std::istringstream in(diag);
    std::string line;
    while (std::getline(in, line)) {
        std::smatch m;
        if (std::regex_match(line, m, header)) {
            out.push_back({m[1] == "error" ? log::Level::Error : log::Level::Warn, m[3].str(), ""});
        } else if (!out.empty() && std::regex_match(line, m, loc)) {
            if (out.back().where.empty())
                out.back().where = fs::path(m[1].str()).filename().string() + ":" + m[2].str() + ":" + m[3].str();
        } else if (!out.empty() && std::regex_match(line, m, caret)) {
            out.back().msg = m[1].str(); // the caret text is the most specific description
        } else if (!out.empty() && std::regex_match(line, m, note)) {
            out.back().msg += " (" + m[1].str() + ")";
        } else if (std::regex_match(line, m, classic)) {
            bool err = m[3].str().rfind("error", 0) == 0;
            out.push_back({err ? log::Level::Error : log::Level::Warn, m[3].str(),
                           fs::path(m[1].str()).filename().string() + ":" + m[2].str()});
        }
    }
    for (auto& d : out) log::write(d.level, "shader", d.msg, d.where);
    if (out.empty() && !diag.empty())
        log::write(isError ? log::Level::Error : log::Level::Warn, "shader", diag);
}

float4 f4(float3 v, float w = 0) { return {v.x, v.y, v.z, w}; }

} // namespace

const char* debugViewName(DebugView v) { return kDebugViewNames[(int)v]; }

std::optional<DebugView> parseDebugView(const std::string& s) {
    for (int i = 0; i < (int)DebugView::Count; ++i)
        if (s == kDebugViewNames[i]) return (DebugView)i;
    return std::nullopt;
}

std::string Renderer::applySettings(const nlohmann::json& j) {
    if (!j.is_object()) return "render settings must be an object, got " + j.dump();
    RenderSettings n = settings_;
    for (auto& [k, v] : j.items()) {
        if (k == "scale") {
            if (!v.is_number()) return "'scale' must be a number (0.33-1), got " + v.dump();
            n.scale = std::clamp(v.get<float>(), 0.33f, 1.f);
        } else if (k == "upscaler") {
            if (v == "taa" || v == true) n.upscaler = Upscaler::Taa;
            else if (v == "off" || v == false) n.upscaler = Upscaler::Off;
            else if (v == "metalfx") {
                if (upscaleMax_ <= 0) return "MetalFX temporal upscaling is not supported on this GPU (use \"taa\")";
                n.upscaler = Upscaler::MetalFX;
            } else return "'upscaler' must be \"taa\", \"metalfx\" or \"off\", got " + v.dump();
        } else if (k == "view") {
            auto dv = v.is_string() ? parseDebugView(v.get<std::string>()) : std::nullopt;
            if (!dv) {
                std::string valid;
                for (auto* name : kDebugViewNames) valid += std::string(valid.empty() ? "" : ", ") + name;
                return "'view' must be one of: " + valid + "; got " + v.dump();
            }
            n.view = *dv;
        } else if (k == "gi") {
            int mode = -1;
            if (v == true) mode = (int)GiMode::Auto;
            else if (v == false) mode = (int)GiMode::Off;
            else if (v.is_string())
                for (int i = 0; i < 4; ++i)
                    if (v == kGiModeNames[i]) mode = i;
            if (mode < 0) return "'gi' must be \"auto\", \"hardware\", \"software\" or \"off\", got " + v.dump();
            if (mode == (int)GiMode::Hardware && !device_->info().rayTracing)
                return "this GPU has no ray tracing; use \"software\" or \"auto\" for 'gi'";
            n.gi.mode = (GiMode)mode;
        } else if (k == "giProbes") {
            if (!v.is_number()) return "'giProbes' must be a number (probes updated per frame, 64-8192), got " + v.dump();
            n.gi.probesPerFrame = (uint32_t)std::clamp(v.get<int>(), 64, 8192);
        } else if (k == "reflections") {
            int mode = -1;
            if (v == true) mode = (int)ReflMode::Auto;
            else if (v == false) mode = (int)ReflMode::Off;
            else if (v.is_string())
                for (int i = 0; i < 4; ++i)
                    if (v == kReflModeNames[i]) mode = i;
            if (mode < 0) return "'reflections' must be \"auto\", \"hardware\", \"screen\" or \"off\", got " + v.dump();
            if (mode == (int)ReflMode::Hardware && !device_->info().rayTracing)
                return "this GPU has no ray tracing; use \"screen\" or \"auto\" for 'reflections'";
            n.reflections = (ReflMode)mode;
        } else if (k == "textureBudget") {
            if (!v.is_number()) return "'textureBudget' must be a number of MB (1-16384), got " + v.dump();
            n.textureBudgetMB = std::clamp(v.get<int>(), 1, 16384);
        } else if (k == "motionBlur") {
            if (v == false || v == "off") n.motionBlur = 0;
            else if (v == true || v == "on") n.motionBlur = 0.5f;
            else if (v.is_number()) n.motionBlur = std::clamp(v.get<float>(), 0.f, 1.f);
            else return "'motionBlur' must be a shutter fraction 0-1 (0.5 is film's 180 degrees; 0 = off), got " + v.dump();
        } else if (k == "dof") {
            if (v == true || v == "on") n.dof = true;
            else if (v == false || v == "off") n.dof = false;
            else return "'dof' must be \"on\" or \"off\", got " + v.dump();
        } else if (k == "clouds" || k == "volumetricFog" || k == "rain") {
            bool on;
            if (v == true || v == "on") on = true;
            else if (v == false || v == "off") on = false;
            else return "'" + k + "' must be \"on\" or \"off\", got " + v.dump();
            (k == "clouds" ? n.clouds : k == "rain" ? n.rain : n.volumetricFog) = on;
        } else {
            return "unknown render setting '" + k +
                   "' (valid: scale, upscaler, view, gi, giProbes, reflections, clouds, volumetricFog, rain, textureBudget, dof, "
                   "motionBlur)";
        }
    }
    settings_ = n;
    assets_->textureStreamer().setBudget((uint64_t)settings_.textureBudgetMB << 20);
    return "";
}

nlohmann::json Renderer::settingsJson() const {
    return {{"scale", std::round(settings_.scale * 100.f) / 100.f},
            {"upscaler", settings_.upscaler == Upscaler::Taa ? "taa" : settings_.upscaler == Upscaler::MetalFX ? "metalfx" : "off"},
            {"view", debugViewName(settings_.view)},
            {"gi", kGiModeNames[(int)settings_.gi.mode]},
            {"giProbes", settings_.gi.probesPerFrame},
            {"reflections", kReflModeNames[(int)settings_.reflections]},
            {"clouds", settings_.clouds ? "on" : "off"},
            {"volumetricFog", settings_.volumetricFog ? "on" : "off"},
            {"rain", settings_.rain ? "on" : "off"},
            {"textureBudget", settings_.textureBudgetMB},
            {"dof", settings_.dof ? "on" : "off"},
            {"motionBlur", std::round(settings_.motionBlur * 100.f) / 100.f}};
}

std::string Renderer::upscalerStatus() const {
    if (!window_.upscalerError.empty()) return "upscaler off (" + window_.upscalerError + ")";
    if (window_.mode == Upscaler::Off)
        return settings_.upscaler == Upscaler::Off ? "upscaler off, no anti-aliasing" : "upscaler off (debug view)";
    return std::format("{} {}x{} -> {}x{}", window_.mode == Upscaler::Taa ? "TAAU" : "MetalFX", window_.inW, window_.inH,
                       window_.w, window_.h);
}

Renderer::Renderer(rhi::Device* device, Assets* assets, fs::path shaderDir, fs::path cacheDir, fs::path slangc)
    : device_(device), assets_(assets), shaderDir_(std::move(shaderDir)), compiler_(std::move(slangc), std::move(cacheDir)) {
    auto rt = [&](uint32_t w, uint32_t h, Format f, const char* label, uint32_t mips = 1) {
        return device_->createTexture({.width = w, .height = h, .format = f, .mipLevels = mips, .renderTarget = true, .label = label});
    };
    transmittance_ = rt(kTransmittanceW, kTransmittanceH, Format::RGBA16_FLOAT, "transmittance LUT");
    multiScatter_ = rt(kMultiScatterSize, kMultiScatterSize, Format::RGBA16_FLOAT, "multi-scattering LUT");
    skyView_ = rt(kSkyViewW, kSkyViewH, Format::RGBA16_FLOAT, "sky-view LUT");
    panorama_ = rt(kPanoramaW, kPanoramaH, Format::RGBA16_FLOAT, "sky panorama", 0);
    irradiance_ = rt(kIrradianceW, kIrradianceH, Format::RGBA16_FLOAT, "sky irradiance");
    shadowAtlas_ = rt(kShadowTile * 2, kShadowTile * 2, Format::D32_FLOAT, "shadow atlas");
    linearClamp_ = device_->createSampler({.filter = rhi::Filter::Linear, .address = rhi::AddressMode::Clamp, .maxAnisotropy = 1});
    latLong_ = device_->createSampler(
        {.filter = rhi::Filter::Linear, .address = rhi::AddressMode::Repeat, .clampV = true, .maxAnisotropy = 1});
    shadowCmp_ = device_->createSampler({.filter = rhi::Filter::Linear,
                                         .address = rhi::AddressMode::Clamp,
                                         .maxAnisotropy = 1,
                                         .compare = rhi::CompareOp::GreaterEqual});
    device_->upscalerScaleRange(upscaleMin_, upscaleMax_);
    weatherInit();
    {
        std::vector<uint8_t> zeros(256, 0);
        zeroBuffer_ = device_->createBuffer({zeros.size(), zeros.data(), "zero"});
    }
    window_.name = "window";
    capture_.name = "capture";
}

Renderer::~Renderer() {
    destroySet(meshSet_);
    destroySet(atmoSet_);
    destroySet(postSet_);
    destroySet(lensSet_);
    destroySet(uiSet_);
    destroySet(gameUiSet_);
    for (rhi::TextureHandle t : gameUiTextures_) device_->destroyTexture(t);
    destroySet(giSet_);
    destroySet(giRtSet_);
    destroySet(reflSet_);
    destroySet(reflRtSet_);
    weatherDestroy();
    waterDestroy();
    giDestroy();
    if (zeroBuffer_) device_->destroyBuffer(zeroBuffer_);
    for (auto t : uiTextures_) device_->destroyTexture(t);
    destroyTargets(window_);
    destroyTargets(capture_);
    for (Targets* t : {&window_, &capture_})
        for (auto e : t->exposure)
            if (e) device_->destroyTexture(e);
    for (auto t : {transmittance_, multiScatter_, skyView_, panorama_, irradiance_, shadowAtlas_, captureColor_,
                   terrainHeight_, terrainNormal_})
        if (t) device_->destroyTexture(t);
}

void Renderer::ensureTerrainGpu(const TerrainData& t) {
    if (t.revision == terrainRevision_ && terrainHeight_) return;
    terrainRevision_ = t.revision;
    for (auto* h : {&terrainHeight_, &terrainNormal_})
        if (*h) device_->destroyTexture(*h), *h = {};
    rhi::TextureDesc d;
    d.width = d.height = t.n;
    d.format = Format::R32_FLOAT;
    d.label = "terrain heights";
    terrainHeight_ = device_->createTexture(d);
    device_->uploadTexture(terrainHeight_, t.heights.data(), (size_t)t.n * 4);
    // Normals from central differences, packed xz (0..1) + y.
    std::vector<uint32_t> normals((size_t)t.n * t.n);
    float s2 = 2.f * t.desc.spacing;
    jobs::parallelFor(t.n, [&](size_t z) {
        for (uint32_t x = 0; x < t.n; ++x) {
            float dx = t.sample((int)x + 1, (int)z) - t.sample((int)x - 1, (int)z);
            float dz = t.sample((int)x, (int)z + 1) - t.sample((int)x, (int)z - 1);
            float3 nrm = normalize(float3{-dx, s2, -dz});
            auto q = [](float v) { return (uint32_t)std::lround(std::clamp(v * 0.5f + 0.5f, 0.f, 1.f) * 255.f); };
            uint32_t road = t.roadMask.empty() ? 0u : t.roadMask[z * t.n + x];
            normals[z * t.n + x] = q(nrm.x) | q(nrm.y) << 8 | q(nrm.z) << 16 | road << 24; // alpha: road shoulder
        }
    }, 16);
    d.format = Format::RGBA8_UNORM;
    d.label = "terrain normals";
    terrainNormal_ = device_->createTexture(d);
    device_->uploadTexture(terrainNormal_, normals.data(), (size_t)t.n * 4);
}

namespace {

// CDLOD (Strugar 2009) quadtree selection. Each selected node becomes a patch float4(x, z, size, lod).
struct TerrainSelect {
    const TerrainData& t;
    float3 eye;
    const Frustum* frustum; // null: no frustum culling (shadow casters)
    float ranges[kTerrainMaxLods];
    std::vector<float4>& out;

    static float boxDist2(float3 p, float3 lo, float3 hi) {
        float dx = std::max({lo.x - p.x, 0.f, p.x - hi.x});
        float dy = std::max({lo.y - p.y, 0.f, p.y - hi.y});
        float dz = std::max({lo.z - p.z, 0.f, p.z - hi.z});
        return dx * dx + dy * dy + dz * dz;
    }
    // Returns false if the node is outside this LOD's range (the parent then draws the area itself).
    bool select(uint32_t lod, uint32_t nx, uint32_t nz) {
        float size = TerrainData::kLeafCells * t.desc.spacing * float(1u << lod);
        float2 mm = t.nodeRange(lod, nx, nz);
        float3 lo{t.origin.x + nx * size, mm.x, t.origin.y + nz * size};
        float3 hi{lo.x + size, mm.y, lo.z + size};
        if (boxDist2(eye, lo, hi) > ranges[lod] * ranges[lod]) return false;
        if (frustum) {
            float3 c = (lo + hi) * 0.5f;
            if (!frustum->visible(c, length(hi - c))) return true; // handled: culled
        }
        if (lod == 0 || boxDist2(eye, lo, hi) > ranges[lod - 1] * ranges[lod - 1]) {
            out.push_back({lo.x, lo.z, size, (float)lod});
            return true;
        }
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t cx = nx * 2 + (k & 1), cz = nz * 2 + (k >> 1);
            if (!select(lod - 1, cx, cz)) {
                // Child is beyond the finer range: draw it at its own size, fully morphed to this LOD's density.
                float cs = size * 0.5f;
                float2 cm = t.nodeRange(lod - 1, cx, cz);
                float3 clo{t.origin.x + cx * cs, cm.x, t.origin.y + cz * cs}, chi{clo.x + cs, cm.y, clo.z + cs};
                float3 cc = (clo + chi) * 0.5f;
                if (!frustum || frustum->visible(cc, length(chi - cc))) out.push_back({clo.x, clo.z, cs, (float)(lod - 1)});
            }
        }
        return true;
    }
};

} // namespace

bool Renderer::isShaderFile(const fs::path& p) const {
    std::error_code ec;
    return p.extension() == ".slang" && fs::equivalent(p.parent_path(), shaderDir_, ec);
}

void Renderer::destroySet(PipelineSet& set) {
    for (auto h : set.handles)
        if (h) device_->destroyPipeline(h);
    set.handles.clear();
}

// Compile one shader file and build all its pipelines. On any failure the previous set stays active.
bool Renderer::loadSet(const char* file, PipelineSet& set, const std::vector<GraphicsPipelineDesc>& descs) {
    ShaderResult r = compiler_.compile(shaderDir_ / file, device_->shaderTarget());
    ++(r.cached ? shadersCached_ : shadersBuilt_);
    if (!r.ok) {
        logDiagnostics(r.diagnostics, true);
        return false;
    }
    if (!r.diagnostics.empty()) logDiagnostics(r.diagnostics, false);
    PipelineSet fresh;
    for (GraphicsPipelineDesc d : descs) {
        d.source = r.source;
        std::string err;
        rhi::PipelineHandle p = device_->createPipeline(d, err);
        if (!p) {
            log::write(log::Level::Error, "shader", "pipeline '" + d.label + "' failed: " + err, file);
            destroySet(fresh);
            return false;
        }
        fresh.handles.push_back(p);
    }
    destroySet(set);
    set = std::move(fresh);
    return true;
}

bool Renderer::loadShaders() {
    auto pipe = [](const char* label, const char* vs, const char* fs, Format color, Format depth = Format::Unknown,
                   rhi::CompareOp cmp = rhi::CompareOp::Greater, bool write = true) {
        GraphicsPipelineDesc d;
        d.label = label;
        d.vertexEntry = vs;
        d.fragmentEntry = fs;
        d.colorFormat = color;
        d.depthFormat = depth;
        d.depthCompare = cmp;
        d.depthWrite = write;
        return d;
    };
    const Format hdr = Format::RGBA16_FLOAT, D = Format::D32_FLOAT;
    std::vector<std::string> failed;
    auto t0 = std::chrono::steady_clock::now();
    shadersCached_ = shadersBuilt_ = 0;
    auto withMotion = [](GraphicsPipelineDesc d) { // the scene pass's targets: color, motion, reflection inputs
        d.colorFormat1 = Format::RG16_FLOAT;
        d.colorFormat2 = Format::RGBA16_FLOAT;
        d.colorFormat3 = Format::RGBA8_UNORM;
        return d;
    };
    if (!loadSet("mesh.slang", meshSet_,
                 {withMotion(pipe("mesh", "vsMain", "fsMain", hdr, D)), pipe("shadow", "vsShadow", "", Format::Unknown, D),
                  pipe("shadow cutout", "vsShadow", "fsShadowCutout", Format::Unknown, D),
                  withMotion(pipe("mesh wireframe", "vsMain", "fsMain", hdr, D, rhi::CompareOp::GreaterEqual, false)),
                  withMotion(pipe("terrain", "vsTerrain", "fsTerrain", hdr, D)),
                  pipe("terrain shadow", "vsTerrainShadow", "", Format::Unknown, D),
                  withMotion(pipe("terrain wireframe", "vsTerrain", "fsTerrainWire", hdr, D, rhi::CompareOp::GreaterEqual, false)),
                  pipe("clear depth", "vsClearDepth", "", Format::Unknown, D, rhi::CompareOp::Always),
                  withMotion(pipe("mesh cutout", "vsMain", "fsMainCutout", hdr, D))}))
        failed.push_back("mesh.slang");
    if (!loadSet("atmosphere.slang", atmoSet_,
                 {pipe("transmittance", "vsFullscreen", "fsTransmittance", hdr),
                  pipe("multi-scattering", "vsFullscreen", "fsMultiScatter", hdr),
                  pipe("sky-view", "vsFullscreen", "fsSkyView", hdr), pipe("panorama", "vsFullscreen", "fsPanorama", hdr),
                  pipe("irradiance", "vsFullscreen", "fsIrradiance", hdr),
                  withMotion(pipe("sky", "vsFullscreen", "fsSky", hdr, D, rhi::CompareOp::GreaterEqual, false))}))
        failed.push_back("atmosphere.slang");
    if (!loadSet("post.slang", postSet_,
                 {pipe("luminance", "vsFullscreen", "fsLuminance", hdr),
                  pipe("exposure", "vsFullscreen", "fsExposure", Format::R32_FLOAT),
                  pipe("bloom down", "vsFullscreen", "fsBloomDown", Format::RG11B10_FLOAT),
                  pipe("bloom up", "vsFullscreen", "fsBloomUp", Format::RG11B10_FLOAT),
                  pipe("tonemap", "vsFullscreen", "fsTonemap", device_->backbufferFormat()),
                  pipe("taa", "vsFullscreen", "fsTaa", hdr)}))
        failed.push_back("post.slang");
    if (!loadSet("lens.slang", lensSet_,
                 {pipe("focus", "vsFullscreen", "fsFocus", Format::R32_FLOAT),
                  pipe("dof down", "vsFullscreen", "fsDofDown", hdr),
                  pipe("dof tiles", "vsFullscreen", "fsDofTiles", Format::RG16_FLOAT),
                  pipe("dof blur", "vsFullscreen", "fsDofBlur", hdr),
                  pipe("dof filter", "vsFullscreen", "fsDofFilter", hdr),
                  pipe("dof composite", "vsFullscreen", "fsDofComposite", hdr),
                  pipe("motion blur tile rows", "vsFullscreen", "fsMbTilesX", Format::RG16_FLOAT),
                  pipe("motion blur tiles", "vsFullscreen", "fsMbTiles", Format::RG16_FLOAT),
                  pipe("motion blur neighbours", "vsFullscreen", "fsMbNeighbor", Format::RG16_FLOAT),
                  pipe("motion blur", "vsFullscreen", "fsMbGather", hdr),
                  pipe("motion blur composite", "vsFullscreen", "fsMbComposite", hdr)}))
        failed.push_back("lens.slang");
    {
        GraphicsPipelineDesc ui = pipe("ui", "vsUi", "fsUi", device_->backbufferFormat());
        ui.blend = GraphicsPipelineDesc::Blend::Alpha;
        ui.depthWrite = false;
        if (!loadSet("ui.slang", uiSet_, {ui})) failed.push_back("ui.slang");
        GraphicsPipelineDesc gameUi = pipe("game ui", "vsGameUi", "fsGameUi", device_->backbufferFormat());
        gameUi.blend = GraphicsPipelineDesc::Blend::Premultiplied;
        gameUi.depthWrite = false;
        if (!loadSet("game_ui.slang", gameUiSet_, {gameUi})) failed.push_back("game_ui.slang");
    }
    {
        auto tile = [&](const char* label, const char* vs, const char* fs, Format f) {
            GraphicsPipelineDesc d = pipe(label, vs, fs, f);
            d.blend = GraphicsPipelineDesc::Blend::Constant; // k = 1 - hysteresis
            d.depthWrite = false;
            return d;
        };
        if (!loadSet("gi.slang", giSet_,
                     {tile("gi irradiance", "vsTileIrradiance", "fsUpdateIrradiance", hdr),
                      tile("gi distance", "vsTileDistance", "fsUpdateDistance", Format::RG16_FLOAT),
                      tile("gi reset", "vsTileIrradiance", "fsResetProbe", hdr),
                      pipe("gi trace software", "vsGiFullscreen", "fsTraceSoftware", hdr)}))
            failed.push_back("gi.slang");
        if (device_->info().rayTracing &&
            !loadSet("gi_rt.slang", giRtSet_, {pipe("gi trace", "vsGiFullscreen", "fsTrace", hdr)})) {
            gi_.hwError = "gi_rt.slang failed to compile";
            failed.push_back("gi_rt.slang");
        }
    }
    {
        GraphicsPipelineDesc composite = pipe("reflect composite", "vsReflFullscreen", "fsComposite", hdr);
        composite.blend = GraphicsPipelineDesc::Blend::Additive;
        if (!loadSet("reflect.slang", reflSet_,
                     {pipe("reflect trace screen", "vsReflFullscreen", "fsTraceScreen", hdr),
                      pipe("reflect resolve", "vsReflFullscreen", "fsResolve", hdr), composite}))
            failed.push_back("reflect.slang");
        if (device_->info().rayTracing &&
            !loadSet("reflect_rt.slang", reflRtSet_, {pipe("reflect trace", "vsReflFullscreen", "fsTraceHardware", hdr)}))
            failed.push_back("reflect_rt.slang");
    }
    weatherShaders(failed);
    waterShaders(failed);
    lutsDirty_ = true;
    if (failed.empty()) {
        shaderStatus_ = "ok";
        shaderMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        log::info("shader", "compiled mesh, atmosphere, post, ui, gi, reflect, clouds, fog, rain, water{} in {:.0f} ms "
                  "({} of {} from the cook cache)", device_->info().rayTracing ? " (+ ray tracing)" : "", shaderMs_,
                  shadersCached_, shadersCached_ + shadersBuilt_);
        return true;
    }
    shaderStatus_ = "error in";
    for (auto& f : failed) shaderStatus_ += " " + f;
    shaderStatus_ += " (see logs; previous version still running)";
    return false;
}

void Renderer::setWindowSize(uint32_t w, uint32_t h) {
    if (!w || !h) return;
    windowW_ = w;
    windowH_ = h;
}

void Renderer::destroyTargets(Targets& t) {
    for (auto h : {t.hdr, t.depth, t.motion, t.lum, t.hdrOut, t.history[0], t.history[1], t.reflSurface, t.reflWeight,
                   t.reflTrace, t.reflHistory[0], t.reflHistory[1], t.cloudTrace, t.cloudHistory[0], t.cloudHistory[1],
                   t.fogTrace, t.fogHistory[0], t.fogHistory[1], t.waterColor, t.waterDepth, t.lens[0], t.lens[1],
                   t.dofHalf, t.dofBlur, t.dofTiles, t.mbRows, t.mbTiles, t.mbNeighbor})
        if (h) device_->destroyTexture(h);
    t.lens[0] = t.lens[1] = t.dofHalf = t.dofBlur = t.dofTiles = t.mbRows = t.mbTiles = t.mbNeighbor = {};
    t.cloudTrace = t.cloudHistory[0] = t.cloudHistory[1] = t.fogTrace = t.fogHistory[0] = t.fogHistory[1] = {};
    t.cloudValid = t.fogValid = false;
    t.waterColor = t.waterDepth = {};
    t.history[0] = t.history[1] = {};
    t.reflSurface = t.reflWeight = t.reflTrace = t.reflHistory[0] = t.reflHistory[1] = {};
    t.reflValid = false;
    for (auto h : t.bloomDown) device_->destroyTexture(h);
    for (auto h : t.bloomUp) device_->destroyTexture(h);
    t.hdr = t.depth = t.motion = t.lum = t.hdrOut = {};
    t.bloomDown.clear();
    t.bloomUp.clear();
    t.bloomSize.clear();
    t.upscaler.reset();
    t.w = t.h = t.inW = t.inH = 0;
    t.hasHistory = false;
}

void Renderer::ensureTargets(Targets& t, uint32_t w, uint32_t h, Upscaler mode) {
    if (!t.exposure[0]) {
        float initial = exposureFromEv(kInitialEv);
        for (auto& e : t.exposure) {
            e = device_->createTexture({.width = 1, .height = 1, .format = Format::R32_FLOAT, .renderTarget = true, .label = "exposure"});
            device_->uploadTexture(e, &initial);
        }
        t.fresh = true;
    }
    uint32_t inW = w, inH = h;
    if (mode != Upscaler::Off) {
        float s = settings_.scale;
        if (mode == Upscaler::MetalFX) // MetalFX supports output/input ratios in [upscaleMin_, upscaleMax_]
            s = std::clamp(s, 1.f / upscaleMax_, 1.f / std::max(upscaleMin_, 1.f));
        inW = std::max(1u, (uint32_t)std::lround(w * s));
        inH = std::max(1u, (uint32_t)std::lround(h * s));
    }
    if (t.w == w && t.h == h && t.inW == inW && t.inH == inH && t.mode == mode) return;
    destroyTargets(t);
    t.w = w;
    t.h = h;
    t.inW = inW;
    t.inH = inH;
    t.mode = mode;
    t.upscalerError.clear();
    auto rt = [&](uint32_t tw, uint32_t th, Format f, const char* label, uint32_t mips = 1, bool storage = false) {
        return device_->createTexture({.width = tw, .height = th, .format = f, .mipLevels = mips, .renderTarget = true,
                                       .storage = storage, .label = label});
    };
    t.hdr = rt(inW, inH, Format::RGBA16_FLOAT, "hdr");
    t.depth = rt(inW, inH, Format::D32_FLOAT, "depth");
    t.motion = rt(inW, inH, Format::RG16_FLOAT, "motion");
    t.reflSurface = rt(inW, inH, Format::RGBA16_FLOAT, "reflection surface");
    t.reflWeight = rt(inW, inH, Format::RGBA8_UNORM, "reflection weight");
    t.reflTrace = rt((inW + 1) / 2, (inH + 1) / 2, Format::RGBA16_FLOAT, "reflection rays");
    t.reflHistory[0] = rt(inW, inH, Format::RGBA16_FLOAT, "reflections");
    t.reflHistory[1] = rt(inW, inH, Format::RGBA16_FLOAT, "reflections");
    t.cloudTrace = rt((inW + 3) / 4, (inH + 3) / 4, Format::RGBA16_FLOAT, "cloud rays");
    t.cloudHistory[0] = rt((inW + 3) / 4, (inH + 3) / 4, Format::RGBA16_FLOAT, "clouds");
    t.cloudHistory[1] = rt((inW + 3) / 4, (inH + 3) / 4, Format::RGBA16_FLOAT, "clouds");
    t.fogTrace = rt((inW + 1) / 2, (inH + 1) / 2, Format::RGBA16_FLOAT, "fog rays");
    t.fogHistory[0] = rt(inW, inH, Format::RGBA16_FLOAT, "fog");
    t.fogHistory[1] = rt(inW, inH, Format::RGBA16_FLOAT, "fog");
    t.waterColor = rt(inW, inH, Format::RGBA16_FLOAT, "scene under water");
    t.waterDepth = rt(inW, inH, Format::R32_FLOAT, "depth under water");
    if (mode == Upscaler::Taa) {
        t.history[0] = rt(w, h, Format::RGBA16_FLOAT, "taa history");
        t.history[1] = rt(w, h, Format::RGBA16_FLOAT, "taa history");
    } else if (mode == Upscaler::MetalFX) {
        t.hdrOut = rt(w, h, Format::RGBA16_FLOAT, "hdr upscaled", 1, true);
        std::string err;
        t.upscaler = device_->createUpscaler({.inputWidth = inW, .inputHeight = inH, .outputWidth = w, .outputHeight = h}, err);
        if (!t.upscaler) {
            log::warn("render", "MetalFX unavailable ({}); using TAAU", err);
            t.upscalerError = err;
            settings_.upscaler = Upscaler::Taa;
        }
    }
    t.lum = rt(kLumW, kLumH, Format::RGBA16_FLOAT, "luminance", 0);
    createLensTargets(t);
    uint32_t bw = std::max(w / 2, 1u), bh = std::max(h / 2, 1u);
    for (uint32_t i = 0; i < kBloomLevels && bw >= 4 && bh >= 4; ++i) {
        t.bloomDown.push_back(rt(bw, bh, Format::RG11B10_FLOAT, "bloom down"));
        t.bloomUp.push_back(rt(bw, bh, Format::RG11B10_FLOAT, "bloom up"));
        t.bloomSize.push_back({bw, bh});
        bw = std::max(bw / 2, 1u);
        bh = std::max(bh / 2, 1u);
    }
}

View Renderer::cameraView(World& world, float aspect, uint32_t heightPx, const CaptureCamera* ov) {
    View v;
    v.heightPx = heightPx;
    v.aspect = aspect;
    Transform t{.pos = {0, 1.6f, 5}, .rot = quatFromEuler({-10, 0, 0})};
    Camera cam;
    v.camera = "default";
    flecs::entity chosen = world.activeCamera();
    if (chosen) {
        t = chosen.get<Transform>();
        cam = chosen.get<Camera>();
        v.camera = chosen.name().c_str();
        if (world.viewFov > 0) cam.fov = world.viewFov; // a cutscene or scripted shot
        if (world.viewAperture >= 0) cam.focus = world.viewFocus, cam.aperture = world.viewAperture;
        v.cut = world.cameraCut;
    }
    if (ov) {
        if (ov->pos) t.pos = *ov->pos;
        if (ov->rot) t.rot = quatFromEuler(*ov->rot);
        if (ov->target) {
            float3 d = normalize(*ov->target - t.pos);
            float pitch = std::asin(std::clamp(d.y, -1.f, 1.f)) * kRadToDeg;
            float yaw = std::atan2(-d.x, -d.z) * kRadToDeg; // yaw 0 looks down -Z
            t.rot = quatFromEuler({pitch, yaw, 0});
        }
        if (ov->fov) cam.fov = *ov->fov;
        if (ov->focus) cam.focus = *ov->focus;
        if (ov->aperture) cam.aperture = *ov->aperture;
        if (ov->pos || ov->rot || ov->target || ov->fov) v.camera = "look override";
    }
    v.pos = t.pos;
    v.forward = normalize(t.rot.rotate({0, 0, -1}));
    v.fovY = std::clamp(cam.fov, 1.f, 170.f) * kDegToRad;
    v.nearZ = std::max(cam.near, 0.001f);
    v.focus = cam.focus;
    v.aperture = cam.aperture;
    v.view = inverse(trs(t.pos, t.rot, {1, 1, 1}));
    v.proj = perspectiveReverseZ(v.fovY, aspect, v.nearZ);
    v.viewProj = v.proj * v.view;
    return v;
}

Renderer::FramePlan Renderer::prepare(World& world, const View& view) {
    auto prepStart = std::chrono::steady_clock::now();
    FramePlan plan;
    RenderStats& st = plan.stats;
    Frustum frustum(view.viewProj);
    float pxPerUnitAt1m = view.heightPx / (2.f * std::tan(view.fovY * 0.5f));
    uint64_t hidden = std::string_view(view.camera) == "look override" ? 0 : world.hiddenInView;

    // Main light: the sun, or the moon once the sun is well below the horizon. Cascades first: object culling needs them.
    const Environment& env = world.env;
    // Rain occlusion: a top-down depth map around the camera of what is above the rain (roofs, awnings).
    const bool rainOcc = env.rain > 0.01f && settings_.rain;
    const float rainR = kRainOccRange * 0.5f, rainLo = view.pos.y - 20.f, rainHi = view.pos.y + 200.f;
    float rcx = 0, rcz = 0;
    if (rainOcc) {
        float texel = kRainOccRange / kRainOccSize;
        rcx = std::floor(view.pos.x / texel) * texel; // whole texels: the map doesn't shimmer as the camera moves
        rcz = std::floor(view.pos.z / texel) * texel;
        float4x4& m = plan.rainOccViewProj;
        m = {};
        m.m[0][0] = 1 / rainR;  m.m[3][0] = -rcx / rainR;  // clip x = (x - cx) / R
        m.m[2][1] = -1 / rainR; m.m[3][1] = rcz / rainR;   // clip y = (cz - z) / R: north up
        m.m[1][2] = 1 / (rainHi - rainLo); m.m[3][2] = -rainLo / (rainHi - rainLo); // depth = height (higher = nearer)
        m.m[3][3] = 1;
    }
    float3 sun = env.sunDirection();
    st.mainLight = sun.y > std::sin(-2.f * kDegToRad) ? 0 : 1;
    float3 L = st.mainLight == 0 ? sun : env.moonDirection();
    st.shadows = L.y > 0.0f && env.shadowDistance > 0;
    if (st.shadows)
        plan.cascades = computeCascades(view.pos, view.forward, view.fovY, view.aspect, view.nearZ, env.shadowDistance, L,
                                        kShadowTile);

    // Gather drawable entities (single-threaded ECS iteration; model pointers cached on the component).
    struct Cand {
        uint64_t id;
        const Transform* t;
        const Model* model;
        const Material* mat;
        bool primitive, shadowOnly;
        int32_t joints = -1, prevJoints = -1; // first skinning matrix in plan.joints (animated models)
    };
    std::vector<Cand> cands;
    cands.reserve(candHint_);
    uint64_t gen = assets_->generation();
    if (queryWorld_ != world.ecs().c_ptr()) { // cached queries: matching tables are tracked, not searched each frame
        queryWorld_ = world.ecs().c_ptr();
        primQuery_ = world.ecs().query_builder<const Transform, const Primitive, const Material*>().without<Hidden>().cached().build();
        modelQuery_ = world.ecs()
                          .query_builder<const Transform, const ModelRef, const Material*, const Animator*>()
                          .without<Hidden>()
                          .without<Primitive>() // primitive wins
                          .cached()
                          .build();
    }
    primQuery_.each([&](flecs::entity e, const Transform& t, const Primitive& p, const Material* mat) {
        cands.push_back({e.id(), &t, assets_->primitive(p.kind), mat, true, e.id() == hidden});
    });
    modelQuery_.each([&](flecs::entity e, const Transform& t, const ModelRef& m, const Material* mat, const Animator* an) {
        if (m.cacheGen != gen) {
            m.cached = assets_->model(m.path);
            m.cacheGen = gen = assets_->generation(); // loading may bump the generation
        }
        const Model* model = (const Model*)m.cached;
        if (!model || !model->error.empty() || model->parts.empty()) return;
        Cand cd{e.id(), &t, model, mat, false, e.id() == hidden};
        if (an && model->skin && an->skin.size() == model->skin->joints.size() && an->prevSkin.size() == an->skin.size() &&
            an->modelSerial == model->serial && plan.joints.size() + 2 * an->skin.size() <= kMaxSkinMatrices) {
            cd.joints = (int32_t)plan.joints.size();
            plan.joints.insert(plan.joints.end(), an->skin.begin(), an->skin.end());
            cd.prevJoints = (int32_t)plan.joints.size();
            plan.joints.insert(plan.joints.end(), an->prevSkin.begin(), an->prevSkin.end());
        }
        cands.push_back(cd);
    });
    candHint_ = cands.size();

    // GI scene: everything near the camera that rays could hit, visible or not.
    if (settings_.gi.mode != GiMode::Off) {
        float reach = gi_.dims.x * 0.5f * gi_.spacing[gi_.cascades - 1] * 1.42f + 50.f;
        for (const Cand& cd : cands) {
            float4x4 M = cd.t->matrix();
            const Model* m = cd.model;
            float3 c = M.transformPoint((m->boundsMin + m->boundsMax) * 0.5f);
            float r = length(m->boundsMax - m->boundsMin) * 0.5f * M.maxScale();
            if (length(c - view.pos) - r > reach) continue;
            GiCandidate gc{m, M, {1, 1, 1, 1}, {0, 0, 0}, 0, cd.id, cd.joints};
            if (cd.mat) {
                gc.tint = cd.mat->color;
                gc.emissive = cd.mat->emissive;
                gc.tintMode = cd.primitive ? kGiTintReplace : kGiTintMultiply;
            }
            plan.giCands.push_back(gc);
        }
    }

    // Build draw items in parallel; only what is visible or casts into a cascade gets constants.
    struct Out {
        std::vector<DrawItem> items;
        std::vector<uint8_t> masks; // bit 0 visible, bits 1-4 cascades
        RenderStats st;
        std::vector<std::pair<uint32_t, float>> texDemand; // streaming slot, screen pixels per UV unit
    };
    constexpr size_t kChunk = 512;
    size_t chunks = (cands.size() + kChunk - 1) / kChunk;
    std::vector<Out> outs(chunks);
    jobs::parallelFor(chunks, [&](size_t ci) {
        Out& o = outs[ci];
        size_t end = std::min(cands.size(), (ci + 1) * kChunk);
        for (size_t k = ci * kChunk; k < end; ++k) {
            const Cand& cd = cands[k];
            const Model* model = cd.model;
            const Transform& t = *cd.t;
            float4x4 worldM = t.matrix();
            for (size_t ni = 0; ni < model->nodes.size(); ++ni) {
                const NodeData& node = model->nodes[ni];
                const MeshPart& part = model->parts[node.part];
                if (part.lods.empty() || part.lods[0].indexCount == 0) continue;
                float4x4 M = worldM * node.local;
                float sc = M.maxScale();
                float3 c = M.transformPoint(part.center);
                float r = part.radius * sc;
                bool skinned = part.skinned && cd.joints >= 0;
                if (skinned) r *= 1.5f; // posed limbs reach outside the rest-pose bounds
                float dist = std::max(length(c - view.pos) - r, view.nearZ);
                float pxPerUnit = pxPerUnitAt1m / dist;
                // Small-object culling: things under a few pixels are skipped, and their shadows a little sooner.
                float px = 2.f * r * pxPerUnit;
                if (px < kMinDrawPx && !cd.shadowOnly) {
                    o.st.tiny++;
                    continue;
                }
                uint8_t mask = 0;
                if (!cd.shadowOnly && frustum.visible(c, r)) mask |= 1;
                if (st.shadows && px >= kMinShadowPx)
                    for (int ca = 0; ca < kCascades; ++ca)
                        if (plan.cascades.c[ca].casterVisible(c, r)) mask |= (uint8_t)(2u << ca);
                if (rainOcc && !cd.shadowOnly && c.y + r > rainLo && std::abs(c.x - rcx) < rainR + r &&
                    std::abs(c.z - rcz) < rainR + r)
                    mask |= 32;
                if (!mask) {
                    o.st.culled++;
                    continue;
                }
                uint32_t lod = 0;
                for (uint32_t i = 1; i < part.lods.size(); ++i) {
                    if (part.lods[i].error * sc * pxPerUnit < 1.0f) lod = i; // under one pixel of error
                    else break;
                }
                const GpuMaterial* gm = &model->materials[std::min<size_t>(part.material, model->materials.size() - 1)];
                MaterialData p = gm->params;
                if (cd.mat && cd.primitive) {
                    p.baseColor = cd.mat->color;
                    p.metallic = cd.mat->metallic;
                    p.roughness = cd.mat->roughness;
                    p.emissive = cd.mat->emissive;
                } else if (cd.mat) {
                    p.baseColor = {p.baseColor.x * cd.mat->color.x, p.baseColor.y * cd.mat->color.y,
                                   p.baseColor.z * cd.mat->color.z, p.baseColor.w * cd.mat->color.w};
                    p.emissive += cd.mat->emissive;
                }
                uint64_t key = cd.id * 1315423911ull ^ (uint64_t)ni * 0x9E3779B97F4A7C15ull;
                DrawItem item{key, model, gm, node.part, lod, p.doubleSided, p.alphaCutoff > 0, c, r, {}, (mask & 30u) != 0};
                if (p.shading == 1 || p.shading == 2) { // roads lie on the ground: no shadow
                    mask &= 1;
                    item.castsShadow = false;
                    if (!mask) {
                        o.st.culled++;
                        continue;
                    }
                }
                item.constants.model = M;
                item.constants.normalMatrix = transpose(inverse(M));
                item.constants.baseColor = p.baseColor;
                item.constants.emissive = f4(p.emissive);
                item.constants.emissive.w = p.shading;
                item.constants.material = {p.metallic, p.roughness, p.alphaCutoff, p.occlusionStrength};
                item.constants.prevModel = M;
                item.constants.extra = {p.normalScale, 0, (float)lod, 0};
                item.constants.skin = skinned ? float4{(float)cd.joints, (float)cd.prevJoints, 1, 0} : float4{};
                o.items.push_back(item);
                o.masks.push_back(mask);
                if ((mask & 1) && gm->stream && part.uvMeters > 0)
                    o.texDemand.emplace_back(gm->stream, part.uvMeters * sc * pxPerUnit);
                if (mask & 1) {
                    o.st.draws++;
                    o.st.triangles += part.lods[lod].indexCount / 3;
                    o.st.lodHistogram[std::min(lod, 3u)]++;
                }
            }
        }
    }, 1);
    size_t total = 0;
    for (auto& o : outs) total += o.items.size();
    for (auto& o : outs) assets_->textureStreamer().demand(o.texDemand); // (captures count too: a look pulls detail in)
    plan.items.reserve(total);
    for (auto& o : outs) {
        for (size_t i = 0; i < o.items.size(); ++i) {
            uint32_t index = (uint32_t)plan.items.size();
            plan.items.push_back(std::move(o.items[i]));
            uint8_t m = o.masks[i];
            if (m & 1) plan.visible.push_back(index);
            for (int ca = 0; ca < kCascades; ++ca)
                if (m & (2u << ca)) {
                    plan.casters[ca].push_back(index);
                    st.shadowDraws++;
                }
            if (m & 32) plan.rainCasters.push_back(index);
        }
        st.draws += o.st.draws;
        st.triangles += o.st.triangles;
        st.culled += o.st.culled;
        st.tiny += o.st.tiny;
        for (int i = 0; i < 4; ++i) st.lodHistogram[i] += o.st.lodHistogram[i];
    }

    // Terrain: CDLOD patches for the view and for each shadow cascade.
    if (world.terrain) {
        const TerrainData& td = *world.terrain;
        ensureTerrainGpu(td);
        plan.terrain = world.terrain;
        TerrainConstants& tc = plan.terrainConstants;
        tc.grid = {td.origin.x, td.origin.y, td.desc.spacing, (float)td.n};
        const TerrainMaterial& m = td.desc.material;
        tc.params = {(float)kTerrainPatchQuads, m.snowLine, std::cos(m.rockSlope * kDegToRad), 0};
        tc.grass = f4(m.grass), tc.dry = f4(m.dry), tc.rock = f4(m.rock), tc.dirt = f4(m.dirt), tc.snow = f4(m.snow);
        TerrainSelect sel{td, view.pos, &frustum, {}, plan.terrainPatches};
        float leaf = TerrainData::kLeafCells * td.desc.spacing;
        uint32_t levels = std::min<uint32_t>(td.levels, kTerrainMaxLods);
        for (uint32_t l = 0; l < levels; ++l) {
            sel.ranges[l] = l + 1 == levels ? 1e9f : 4.f * leaf * float(1u << l);
            float prev = l == 0 ? 0.f : sel.ranges[l - 1];
            float end = l + 1 == levels ? 1e9f : sel.ranges[l];
            tc.morph[l] = {prev + (end - prev) * 0.7f, end, 0, 0};
        }
        sel.select(levels - 1, 0, 0);
        st.terrainPatches = (uint32_t)plan.terrainPatches.size();
        st.terrainTriangles = (uint64_t)st.terrainPatches * kTerrainPatchQuads * kTerrainPatchQuads * 2;
        if (st.shadows) {
            std::vector<float4> all;
            TerrainSelect s2{td, view.pos, nullptr, {}, all};
            std::copy(std::begin(sel.ranges), std::end(sel.ranges), s2.ranges);
            s2.select(levels - 1, 0, 0);
            for (const float4& p : all) {
                float2 mm{td.minHeight, td.maxHeight};
                float3 c{p.x + p.z * 0.5f, (mm.x + mm.y) * 0.5f, p.y + p.z * 0.5f};
                float r = std::sqrt(p.z * p.z * 0.5f + (mm.y - mm.x) * (mm.y - mm.x) * 0.25f);
                for (int c2 = 0; c2 < kCascades; ++c2)
                    if (plan.cascades.c[c2].casterVisible(c, r)) plan.terrainCasters[c2].push_back(p);
            }
        }
    }

    // Sort into instanced runs: same mesh range, culling and material (shadows ignore opaque materials).
    auto key = [&](uint32_t i, bool shadow) {
        const DrawItem& d = plan.items[i];
        const void* mat = (!shadow || d.cutout) ? (const void*)d.material : nullptr;
        return std::tuple(d.model, d.part, d.lod, d.cutout, d.doubleSided, mat);
    };
    auto sortRuns = [&](std::vector<uint32_t>& list, bool shadow) {
        std::sort(list.begin(), list.end(), [&](uint32_t a, uint32_t b) { return key(a, shadow) < key(b, shadow); });
        uint32_t runs = 0;
        for (size_t i = 0; i < list.size(); ++i)
            if (i == 0 || key(list[i], shadow) != key(list[i - 1], shadow)) runs++;
        return runs;
    };
    st.batches = sortRuns(plan.visible, false);
    for (auto& c : plan.casters) st.shadowBatches += sortRuns(c, true);
    sortRuns(plan.rainCasters, true);
    st.prepareMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - prepStart).count();
    return plan;
}

FrameConstants Renderer::frameConstants(const Environment& env, const View& view, const FramePlan& plan,
                                        const Targets& t, float time, float dt, bool instant) const {
    FrameConstants fc{};
    fc.viewProj = view.viewProj; // the caller jitters it when upscaling
    fc.invViewProj = inverse(view.viewProj);
    fc.viewProjNoJitter = view.viewProj;
    fc.prevViewProj = view.viewProj;
    for (int c = 0; c < kCascades; ++c) {
        fc.cascadeViewProj[c] = plan.cascades.c[c].viewProj;
        (&fc.cascadeSplits.x)[c] = plan.cascades.c[c].split;
        (&fc.cascadeTexel.x)[c] = plan.cascades.c[c].texel;
    }
    fc.cameraPos = f4(view.pos, time);
    fc.cameraForward = f4(view.forward);
    fc.viewport = {(float)t.inW, (float)t.inH, 1.f / t.inW, 1.f / t.inH};

    float3 sun = env.sunDirection();
    fc.lightDir[0] = f4(sun, kSunAngularRadius);
    fc.lightDir[1] = f4(-sun, kMoonAngularRadius);
    fc.lightIlluminance[0] = f4(env.sunColor * (kSunIlluminance * env.sunIntensity));
    fc.lightIlluminance[1] = f4(float3{1, 1, 1} * kMoonIlluminance);
    fc.mainLight = {(float)plan.stats.mainLight, env.shadowDistance, plan.stats.shadows ? 1.f : 0.f, 0};

    // Earth's atmosphere (Hillaire 2020 / Bruneton defaults), in km.
    fc.atmoRadii = {6360.f, 6460.f, 0.3f, 0.8f};
    fc.rayleigh = {5.802e-3f, 13.558e-3f, 33.1e-3f, 8.0f};
    fc.mieScattering = {3.996e-3f * env.haze, 3.996e-3f * env.haze, 3.996e-3f * env.haze, 1.2f};
    fc.mieExtinction = {4.40e-3f * env.haze, 4.40e-3f * env.haze, 4.40e-3f * env.haze, 0};
    fc.ozone = {0.650e-3f, 1.881e-3f, 0.085e-3f, 25.f};
    fc.atmoParams = {15.f, std::clamp(view.pos.y * 0.001f, 0.0002f, 90.f), kNightSkyLuminance, env.ambientIntensity};

    float fogExtinction = env.fogVisibility > 0 ? 3.912f / env.fogVisibility : 0.f;
    // Shaders use extinction * exp(-y / height); folding exp(base / height) in moves the reference to fog_base.
    fogExtinction *= (float)std::exp(std::min((double)env.fogBase / env.fogHeight, 60.0));
    fc.fog = {fogExtinction, 1.f / env.fogHeight, kEmissiveNits, 1.f};
    fc.exposureParams = {env.exposure, env.ev100, env.autoExposure ? 1.f : 0.f, dt};
    fc.post = {env.bloom, instant ? 1.f : 0.f, (float)(frameIndex_ % 4096), (float)std::max<size_t>(t.bloomDown.size(), 1)};
    fc.shadowParams = {(float)kShadowTile * 2, (float)kShadowTile, 1.0f, 0};
    return fc;
}

void Renderer::bindCommon(rhi::CommandList* cmd, const FrameConstants& fc, const Targets& t, TextureHandle exclude) {
    cmd->setData(0, &fc, sizeof fc);
    auto bind = [&](uint32_t slot, TextureHandle h) { cmd->setTexture(slot, h.id == exclude.id ? assets_->white() : h); };
    bind(0, transmittance_);
    bind(1, multiScatter_);
    bind(2, skyView_);
    bind(3, panorama_);
    bind(4, irradiance_);
    bind(5, t.exposure[1 - t.current]);
    cmd->setSampler(0, linearClamp_);
    cmd->setSampler(1, latLong_);
}

void Renderer::fullscreenPass(rhi::CommandList* cmd, rhi::PipelineHandle p, TextureHandle target, const FrameConstants& fc,
                              const Targets& t, const PassConstants* pass,
                              std::initializer_list<std::pair<uint32_t, TextureHandle>> inputs) {
    if (!p) return;
    rhi::RenderPassDesc rp;
    rp.color = target;
    rp.clear = false;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(p);
    cmd->setCullMode(rhi::CullMode::None);
    bindCommon(cmd, fc, t, target);
    if (pass) cmd->setData(1, pass, sizeof *pass);
    for (auto& [slot, tex] : inputs) cmd->setTexture(slot, tex);
    cmd->draw(3);
    cmd->endRenderPass();
}

void Renderer::drawRuns(rhi::CommandList* cmd, const FramePlan& plan, const std::vector<uint32_t>& list, bool shadow,
                        const std::function<void(const DrawItem&, DrawConstants&)>& fix,
                        const std::function<void(const DrawItem&)>& onRun) {
    constexpr size_t kMaxRun = 4096; // 1 MB of constants per draw call
    std::vector<DrawConstants> constants;
    constants.reserve(std::min(list.size(), kMaxRun));
    const Model* boundModel = nullptr;
    if (plan.joints.empty()) cmd->setBuffer(7, zeroBuffer_);
    else cmd->setData(7, plan.joints.data(), plan.joints.size() * sizeof(float4x4));
    auto same = [&](const DrawItem& a, const DrawItem& b) {
        bool matters = !shadow || a.cutout;
        return a.model == b.model && a.part == b.part && a.lod == b.lod && a.cutout == b.cutout &&
               a.doubleSided == b.doubleSided && (!matters || a.material == b.material);
    };
    auto tex = [](TextureHandle t, TextureHandle fallback) { return t ? t : fallback; };
    size_t i = 0;
    while (i < list.size()) {
        const DrawItem& first = plan.items[list[i]];
        constants.clear();
        size_t j = i;
        while (j < list.size() && constants.size() < kMaxRun && same(first, plan.items[list[j]])) {
            const DrawItem& it = plan.items[list[j]];
            DrawConstants dc = it.constants;
            fix(it, dc);
            constants.push_back(dc);
            ++j;
        }
        onRun(first);
        if (first.model != boundModel) {
            cmd->setBuffer(2, first.model->vertexBuffer);
            cmd->setBuffer(6, first.model->skinBuffer ? first.model->skinBuffer : zeroBuffer_);
            boundModel = first.model;
        }
        if (!shadow || first.cutout) {
            const GpuMaterial& m = *first.material;
            cmd->setTexture(6, tex(m.baseColor, assets_->white()));
            cmd->setTexture(7, tex(m.metalRough, assets_->white()));
            cmd->setTexture(8, tex(m.normal, assets_->flatNormal()));
            cmd->setTexture(9, tex(m.emissive, assets_->white()));
            cmd->setTexture(10, tex(m.occlusion, assets_->white()));
        }
        cmd->setCullMode(first.doubleSided ? rhi::CullMode::None : rhi::CullMode::Back);
        cmd->setData(1, constants.data(), constants.size() * sizeof(DrawConstants));
        const MeshPart& part = first.model->parts[first.part];
        const LodRange& lod = part.lods[first.lod];
        cmd->drawIndexed(first.model->indexBuffer, lod.indexCount, lod.firstIndex, part.baseVertex,
                         (uint32_t)constants.size());
        i = j;
    }
}

void Renderer::drawTerrain(rhi::CommandList* cmd, const FramePlan& plan, const std::vector<float4>& patches, int cascade) {
    if (!plan.terrain || patches.empty() || !terrainHeight_) return;
    TerrainConstants tc = plan.terrainConstants;
    tc.params.w = (float)std::max(cascade, 0);
    cmd->setData(4, &tc, sizeof tc);
    cmd->setVertexTexture(12, terrainHeight_);
    cmd->setTexture(13, terrainNormal_);
    cmd->setCullMode(rhi::CullMode::Back);
    constexpr size_t kMax = 16384; // 256 KB of patches per call
    for (size_t i = 0; i < patches.size(); i += kMax) {
        size_t n = std::min(kMax, patches.size() - i);
        cmd->setData(3, patches.data() + i, n * sizeof(float4));
        cmd->draw(kTerrainPatchQuads * kTerrainPatchQuads * 6, (uint32_t)n);
    }
}

// Visible meshes with last frame's transforms (for motion vectors). `wireframe` draws the line overlay instead.
void Renderer::drawScene(rhi::CommandList* cmd, const FramePlan& plan, Targets& t, bool wireframe) {
    drawRuns(cmd, plan, plan.visible, false,
             [&](const DrawItem& it, DrawConstants& dc) {
                 if (auto p = t.prevModels.find(it.key); p != t.prevModels.end()) dc.prevModel = p->second;
                 if (!wireframe) t.curModels[it.key] = dc.model;
                 dc.extra.w = wireframe ? 1.f : 0.f;
             },
             [&](const DrawItem& it) {
                 if (!wireframe) cmd->setPipeline(meshSet_[it.cutout ? kMeshCutout : kMesh]);
             });
}

void Renderer::encode(rhi::CommandList* cmd, const Environment& env, const View& view, const FramePlan& plan, Targets& t,
                      TextureHandle output, float time, float dt, bool instant, DebugView debug) {
    if (atmoSet_.handles.empty() || meshSet_.handles.empty() || postSet_.handles.empty()) return;
    bool temporal = t.mode == Upscaler::Taa || (t.mode == Upscaler::MetalFX && t.upscaler);

    // Sub-pixel jitter (Halton 2,3) so the upscaler sees new sample positions every frame.
    View v = view;
    t.jitterX = t.jitterY = 0;
    if (temporal) {
        float ratio = (float)t.w / t.inW;
        uint32_t phases = std::clamp((uint32_t)std::ceil(8.f * ratio * ratio), 8u, 64u);
        t.jitterIndex = t.jitterIndex % phases + 1;
        t.jitterX = halton(t.jitterIndex, 2) - 0.5f;
        t.jitterY = halton(t.jitterIndex, 3) - 0.5f;
        float4x4 proj = view.proj;
        proj.m[2][0] -= 2.f * t.jitterX / t.inW; // +x right in pixels
        proj.m[2][1] += 2.f * t.jitterY / t.inH; // +y down in pixels
        v.viewProj = proj * view.view;
    }
    bool cut = !t.hasHistory || view.cut || length(view.pos - t.prevPos) > 4.f || dot(view.forward, t.prevForward) < 0.8f;

    FrameConstants fc = frameConstants(env, v, plan, t, time, dt, instant);
    fc.viewProjNoJitter = view.viewProj;
    fc.prevViewProj = cut ? view.viewProj : t.prevViewProj;
    bool raw = debug == DebugView::Albedo || debug == DebugView::Normals || debug == DebugView::Material ||
               debug == DebugView::Shadows || debug == DebugView::Lod;
    fc.debug = {(float)debug, raw ? 1.f : 0.f, 0, 0};
    weatherConstants(fc, env, view, dt, debug);
    waterConstants(fc, view, time);
    // GI runs first (it decides whether ray traced reflections are possible), so this is settled before the scene.

    // 1. Sky: LUTs, then the lighting maps derived from them.
    if (lutsDirty_ || env.haze != lutHaze_) {
        fullscreenPass(cmd, atmoSet_[kTransmittance], transmittance_, fc, t);
        fullscreenPass(cmd, atmoSet_[kMultiScatter], multiScatter_, fc, t);
        lutsDirty_ = false;
        lutHaze_ = env.haze;
    }
    fullscreenPass(cmd, atmoSet_[kSkyView], skyView_, fc, t);
    // Clouds (they need the sky-view LUT; the panorama needs their noise): shadow map, then the view.
    cloudPasses(cmd, fc, t, cut);
    if (fc.cloudShadow.w > 0.5f) cmd->mark("clouds");
    {
        rhi::RenderPassDesc rp;
        rp.color = panorama_;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(atmoSet_[kPanorama]);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t, panorama_);
        bindCloudNoise(cmd);
        cmd->draw(3);
        cmd->endRenderPass();
    }
    cmd->generateMips(panorama_);
    fullscreenPass(cmd, atmoSet_[kIrradiance], irradiance_, fc, t);

    cmd->mark("sky");
    // 1b. GI probes: trace and blend this frame's share (or converge all of them, for captures).
    if (giPass_ > 0) {
        giUpdate(cmd, fc, plan, t, view.pos, env, giPass_ == 2 ? 4 : 0);
        cmd->mark(gi_.active ? "gi distance" : "gi");
    }
    reflMode_ = reflectMode(debug);
    if (reflMode_ == ReflMode::Off) t.reflValid = false;
    fc.reflect = {reflMode_ != ReflMode::Off ? 1.f : 0.f, kReflFadeStart, kReflFadeEnd, 0};
    // 2. Shadow atlas: one 2048^2 tile per cascade.
    if (plan.stats.shadows) {
        rhi::RenderPassDesc rp;
        rp.depth = shadowAtlas_;
        rp.storeDepth = true;
        rp.clearDepth = 0.0f;
        rp.clear = plan.keepCascades == 0; // keeping a tile: clear the others one by one below
        cmd->beginRenderPass(rp);
        cmd->setData(0, &fc, sizeof fc);
        cmd->setSampler(2, assets_->sampler());
        for (int c = 0; c < kCascades; ++c) {
            if (plan.keepCascades & (1u << c)) continue;
            cmd->setViewport((float)(c & 1) * kShadowTile, (float)(c >> 1) * kShadowTile, (float)kShadowTile, (float)kShadowTile);
            if (plan.keepCascades) {
                cmd->setDepthBias(0, 0, 0);
                cmd->setCullMode(rhi::CullMode::None);
                cmd->setPipeline(meshSet_[kClearDepth]);
                cmd->draw(3);
            }
            cmd->setDepthBias(-1.0f, -2.5f, 0.0f);
            drawRuns(cmd, plan, plan.casters[c], true,
                     [c](const DrawItem&, DrawConstants& dc) { dc.extra.y = (float)c; },
                     [&](const DrawItem& it) { cmd->setPipeline(it.cutout ? meshSet_[kShadowCutout] : meshSet_[kShadow]); });
            if (!plan.terrainCasters[c].empty()) {
                cmd->setPipeline(meshSet_[kTerrainShadow]);
                drawTerrain(cmd, plan, plan.terrainCasters[c], c);
            }
        }
        cmd->endRenderPass();
    }

    cmd->mark("shadows");
    // 3. HDR scene at the internal resolution: meshes, optional wireframe overlay, then the sky behind them.
    t.curModels.clear();
    {
        rhi::RenderPassDesc rp;
        rp.color = t.hdr;
        rp.color1 = t.motion;
        rp.color2 = t.reflSurface;
        rp.color3 = t.reflWeight;
        rp.depth = t.depth;
        rp.storeDepth = temporal || reflMode_ != ReflMode::Off || fc.volFog.x > 0 || env.rain > 0.01f || fc.waterInfo.x > 0;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(meshSet_[kMesh]);
        bindCommon(cmd, fc, t);
        cmd->setSampler(2, assets_->sampler());
        cmd->setSampler(3, shadowCmp_);
        cmd->setTexture(11, plan.stats.shadows ? shadowAtlas_ : assets_->white());
        cmd->setTexture(16, cloudShadowTexture());
        giBind(cmd);
        drawScene(cmd, plan, t, false);
        if (!plan.terrainPatches.empty()) {
            cmd->setPipeline(meshSet_[kTerrain]);
            drawTerrain(cmd, plan, plan.terrainPatches, -1);
        }
        if (debug == DebugView::Wireframe) {
            cmd->setPipeline(meshSet_[kMeshWire]);
            cmd->setWireframe(true);
            cmd->setDepthBias(0.5f, 1.0f, 0.0f); // reverse-Z: positive pulls lines toward the camera
            drawScene(cmd, plan, t, true);
            if (!plan.terrainPatches.empty()) {
                cmd->setPipeline(meshSet_[kTerrainWire]);
                drawTerrain(cmd, plan, plan.terrainPatches, -1);
            }
            cmd->setWireframe(false);
            cmd->setDepthBias(0, 0, 0);
        }
        cmd->setPipeline(atmoSet_[kSky]);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        bindCloudNoise(cmd);
        cmd->setTexture(8, cloudsTexture(t));
        cmd->draw(3);
        cmd->endRenderPass();
    }

    cmd->mark("scene");
    // 3a. Water surfaces, drawn into the scene's targets (they look through what is already there).
    if (fc.waterInfo.x > 0) {
        waterPasses(cmd, fc, plan, t, view);
        cmd->mark("water");
    }
    // 3b. Reflections on smooth surfaces (water too), added to the HDR scene; then the view through water when the
    // camera is under it.
    if (reflMode_ != ReflMode::Off) {
        reflectPasses(cmd, fc, plan, t, cut);
        cmd->mark("reflect");
    }
    if (fc.waterInfo.y >= 0) {
        underwaterPass(cmd, fc, t);
        cmd->mark("underwater");
    }
    // 3c. Volumetric fog near the camera (light shafts), then rain in front of it all.
    if (fc.volFog.x > 0) {
        fogPasses(cmd, fc, plan, t, cut);
        cmd->mark("fog");
    } else t.fogValid = false;
    if (env.rain > 0.01f && settings_.rain) {
        rainOcclusionPass(cmd, fc, plan);
        rainPass(cmd, fc, plan, env, t, time);
        cmd->mark("rain");
    }
    // 4. Temporal upscale + anti-aliasing to the output resolution.
    TextureHandle scene = t.hdr;
    t.framesSinceReset = cut ? 0 : t.framesSinceReset + 1;
    if (t.mode == Upscaler::Taa) {
        int prev = t.historyCur;
        t.historyCur = 1 - t.historyCur;
        // Accumulate evenly while history is young (a converged image after a few frames), then blend ~10%.
        PassConstants tp{{t.jitterX, t.jitterY, 1.f / (t.framesSinceReset + 1), t.taaStill ? 1.f : 0.f},
                         {(float)t.inW, (float)t.inH, (float)t.w, (float)t.h}};
        fullscreenPass(cmd, postSet_[kTaa], t.history[t.historyCur], fc, t, &tp,
                       {{6, t.hdr}, {7, t.history[prev]}, {9, t.motion}, {10, t.depth}});
        scene = t.history[t.historyCur];
    } else if (temporal) {
        rhi::UpscaleParams up;
        up.color = t.hdr;
        up.depth = t.depth;
        up.motion = t.motion;
        up.output = t.hdrOut;
        up.jitterX = t.jitterX;
        up.jitterY = t.jitterY;
        up.motionScaleX = t.taaStill ? 0.f : (float)t.inW; // motion is stored in UV units
        up.motionScaleY = t.taaStill ? 0.f : (float)t.inH;
        up.reset = cut;
        cmd->upscale(t.upscaler.get(), up);
        scene = t.hdrOut;
    }

    cmd->mark("upscale");
    // 4b. Lens: depth of field, then motion blur (lens.cpp).
    scene = lensPasses(cmd, fc, view, t, scene, cut, instant, dt);
    // 5. Exposure: metered from the HDR image (log-average via mips), adapted over time.
    PassConstants pc{{1.f / t.w, 1.f / t.h, 0, 0}, {}};
    fullscreenPass(cmd, postSet_[kLuminance], t.lum, fc, t, &pc, {{6, scene}});
    cmd->generateMips(t.lum);
    fullscreenPass(cmd, postSet_[kExposure], t.exposure[t.current], fc, t, nullptr, {{6, t.lum}});

    cmd->mark("exposure");
    // 6. Bloom: downsample chain, then upsample adding each level back.
    size_t levels = t.bloomDown.size();
    for (size_t i = 0; i < levels; ++i) {
        uint32_t sw = i == 0 ? t.w : t.bloomSize[i - 1].first, sh = i == 0 ? t.h : t.bloomSize[i - 1].second;
        PassConstants p{{1.f / sw, 1.f / sh, i == 0 ? 1.f : 0.f, 0}, {}};
        fullscreenPass(cmd, postSet_[kBloomDown], t.bloomDown[i], fc, t, &p, {{6, i == 0 ? scene : t.bloomDown[i - 1]}});
    }
    TextureHandle bloom = levels ? t.bloomDown[levels - 1] : assets_->white();
    for (size_t i = levels - 1; levels > 1 && i-- > 0;) {
        PassConstants p{{1.f / t.bloomSize[i + 1].first, 1.f / t.bloomSize[i + 1].second, 0, 0}, {}};
        fullscreenPass(cmd, postSet_[kBloomUp], t.bloomUp[i], fc, t, &p, {{6, bloom}, {7, t.bloomDown[i]}});
        bloom = t.bloomUp[i];
    }

    cmd->mark("bloom");
    // 7. Tonemap to the output.
    fullscreenPass(cmd, postSet_[kTonemap], output, fc, t, nullptr, {{6, scene}, {7, bloom}, {8, t.exposure[t.current]}});

    t.current = 1 - t.current;
    t.fresh = false;
    t.prevViewProj = view.viewProj;
    t.prevPos = view.pos;
    t.prevForward = view.forward;
    t.prevModels.swap(t.curModels);
    t.hasHistory = true;
    frameIndex_++;
}

void Renderer::renderFrame(World& world, float time, bool present, void* ui, const UiFrame* gameUi) {
    if (!windowW_ || !windowH_) return;
    View view = cameraView(world, (float)windowW_ / windowH_, windowH_);
    FramePlan plan = prepare(world, view); // may load assets: do it before taking a drawable
    if (plan.stats.shadows) {
        // Far cascades (2, 3) alternate: the skipped one reuses last frame's tile and matrix. Halves their cost;
        // they cover distant ground where a frame of lag is invisible.
        if (shadowCacheValid_) {
            int keep = (frameIndex_ & 1) ? 2 : 3;
            plan.cascades.c[keep] = shadowCache_.c[keep];
            plan.stats.shadowDraws -= (uint32_t)plan.casters[keep].size();
            plan.casters[keep].clear();
            plan.terrainCasters[keep].clear();
            plan.keepCascades = 1u << keep;
        }
        shadowCache_ = plan.cascades;
        shadowCacheValid_ = true;
    } else {
        shadowCacheValid_ = false;
    }
    stats_ = plan.stats;
    lastView_ = view;
    float dt = lastTime_ < 0 ? 0.f : std::clamp(time - lastTime_, 0.f, 0.25f);
    lastTime_ = time;
    if (!present) return;

    ensureTargets(window_, windowW_, windowH_, settings_.view == DebugView::Lit ? settings_.upscaler : Upscaler::Off);
    rhi::CommandList* cmd = device_->beginFrame();
    if (!cmd) return;
    giPass_ = 1;
    encode(cmd, world.env, view, plan, window_, device_->backbuffer(), time, dt, window_.fresh, settings_.view);
    giPass_ = 0;
    if (gameUi) drawGameUi(cmd, *gameUi, device_->backbuffer(), windowW_, windowH_);
    if (ui) drawUi(cmd, ui, device_->backbuffer());
    device_->endFrame();
}

bool Renderer::capture(World& world, float time, uint32_t w, uint32_t h, std::vector<uint8_t>& rgb,
                       const CaptureCamera* camera, std::optional<DebugView> debugView, bool profile,
                       const UiFrame* gameUi) {
    if (w != captureW_ || h != captureH_) {
        if (captureColor_) device_->destroyTexture(captureColor_);
        captureColor_ = device_->createTexture(
            {.width = w, .height = h, .format = device_->backbufferFormat(), .renderTarget = true, .label = "capture"});
        captureW_ = w;
        captureH_ = h;
    }
    DebugView dv = debugView.value_or(settings_.view);
    ensureTargets(capture_, w, h, dv == DebugView::Lit ? settings_.upscaler : Upscaler::Off);
    View view = cameraView(world, (float)w / h, h, camera);
    FramePlan plan = prepare(world, view);
    captureStats_ = plan.stats;
    shadowCacheValid_ = false; // captures redraw the whole shadow atlas
    capture_.hasHistory = false; // captures start clean: no history from an unrelated earlier capture
    // Motion blur in a capture: the scene camera, one simulation step after markMotion (the play tool's last step).
    bool sceneCamera = !camera || !(camera->pos || camera->rot || camera->target || camera->fov);
    bool moved = mark_.valid && sceneCamera && mark_.tick + 1 == world.simTicks;
    // Frame 1 meters the exposure. With temporal upscaling, further jittered frames let the image converge.
    int frames = capture_.mode != Upscaler::Off ? 12 : 2;
    for (int i = 0; i < frames; ++i) {
        if (moved && i == frames - 1) { // the last frame shows the step's motion; TAA keeps its still history
            capture_.prevViewProj = perspectiveReverseZ(mark_.fovY, (float)w / h, mark_.nearZ) * mark_.view;
            capture_.prevPos = mark_.pos;
            capture_.prevForward = mark_.forward;
            capture_.prevModels = mark_.models;
            capture_.taaStill = true;
        }
        rhi::CommandList* cmd = device_->beginImmediate(profile && i == frames - 1);
        giPass_ = i == 0 ? 2 : 1; // the probes move to this camera and converge, then update as in a window frame
        encode(cmd, world.env, view, plan, capture_, captureColor_, time, 0.f, true, dv);
        giPass_ = 0;
        if (gameUi && i == frames - 1) drawGameUi(cmd, *gameUi, captureColor_, w, h);
        device_->submitImmediateAndWait();
    }
    capture_.taaStill = false;
    captureGpuMs_ = device_->lastImmediateGpuMs();
    captureProfile_ = profile ? device_->lastImmediateProfile() : decltype(captureProfile_){};
    if (!captureProfile_.empty() && captureProfile_.back().first == "other") captureProfile_.back().first = "tonemap";

    std::vector<uint8_t> bgra;
    uint32_t rw = 0, rh = 0;
    if (!device_->readTexture(captureColor_, bgra, rw, rh)) return false;
    rgb.resize((size_t)rw * rh * 3);
    for (size_t i = 0, n = (size_t)rw * rh; i < n; ++i) {
        rgb[i * 3 + 0] = bgra[i * 4 + 2];
        rgb[i * 3 + 1] = bgra[i * 4 + 1];
        rgb[i * 3 + 2] = bgra[i * 4 + 0];
    }
    return true;
}

} // namespace kairn
