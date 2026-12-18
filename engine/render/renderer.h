#pragma once
// M1b renderer: forward PBR into an HDR target, lit by a physically based sky and cascaded sun shadows,
// followed by auto exposure, bloom and AgX tonemapping. Grows into the GPU-driven renderer in M4.
//
// Frame graph (Renderer::encode):
//   [atmosphere LUTs, when the atmosphere changes] -> sky-view LUT -> sky panorama (+mips) -> sky irradiance
//   -> shadow atlas (4 cascades) -> HDR pass (meshes, then sky) -> luminance (+mips) -> exposure
//   -> bloom down/up -> tonemap to the output
#include "core/math.h"
#include "render/ui_frame.h"
#include "render/frame_constants.h"
#include "render/gi.h"
#include "render/shader_compiler.h"
#include "render/shadows.h"
#include "rhi/rhi.h"
#include "terrain/terrain.h"
#include "world/world.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <functional>
#include <vector>

namespace kairn {

class World;
class Assets;
struct Model;
struct GpuMaterial;
struct Environment;

struct View {
    float4x4 view, proj, viewProj;
    float3 pos, forward;
    float fovY = 1.0f;   // radians
    float aspect = 1.0f;
    float nearZ = 0.1f;
    uint32_t heightPx = 720;
    std::string camera;  // entity name, or "default"
    bool cut = false;    // the world says the camera cut this frame
    float focus = 0;     // depth of field: focus distance (m; 0 = autofocus on the screen centre)
    float aperture = 0;  // f-number (0 = no depth of field)
};

// Debug views for `look` (and the window via render.settings). Raw views skip exposure and tonemapping.
enum class DebugView : int { Lit, Albedo, Normals, Material, Lighting, Shadows, Lod, Wireframe, Gi, Reflections, Count };
const char* debugViewName(DebugView v);
std::optional<DebugView> parseDebugView(const std::string& s);

// Quality settings (project.json "render", Luau render.settings). Not part of the scene.
enum class Upscaler : int { Off, Taa, MetalFX };

// Reflections on smooth surfaces: ray traced (needs hardware GI, whose scene the rays use), screen space, or only
// the sky panorama (off). Auto picks the best available. See reflections.cpp and docs/lighting.md.
enum class ReflMode : int { Auto, Hardware, Screen, Off };
constexpr float kReflFadeStart = 0.3f, kReflFadeEnd = 0.5f; // roughness: traced below, sky panorama above
// mesh.slang pipelines, in the order loadShaders creates them (renderer.cpp, weather.cpp).
enum MeshPipe { kMesh, kShadow, kShadowCutout, kMeshWire, kTerrain, kTerrainShadow, kTerrainWire, kClearDepth, kMeshCutout };
constexpr size_t kMaxSkinMatrices = 65536; // per frame (4 MB): this frame + last frame for each animated entity
constexpr float kRainOccRange = 48.f;  // meters across the rain occlusion map (the rain box is 40 m)
constexpr uint32_t kRainOccSize = 384; // its resolution (12.5 cm texels)

struct RenderSettings {
    float scale = 0.75f;               // internal resolution / output resolution when upscaling
    Upscaler upscaler = Upscaler::Taa; // temporal upscaling + anti-aliasing: our TAAU, or MetalFX
    DebugView view = DebugView::Lit;
    GiSettings gi;
    ReflMode reflections = ReflMode::Auto;
    bool clouds = true;         // volumetric clouds (off: clear sky whatever the weather)
    bool volumetricFog = true;  // fog near the camera marched with light shafts (off: analytic fog only)
    bool rain = true;           // rain streaks (wet surfaces stay)
    int textureBudgetMB = 512;  // streamed model textures (docs/shipping.md)
    bool dof = true;            // depth of field, where the camera has an aperture (lens.cpp)
    float motionBlur = 0.5f;    // shutter: the fraction of each frame the "film" is exposed (0 = no motion blur)
};

// Camera override for a capture; unset fields come from the scene camera.
struct CaptureCamera {
    std::optional<float3> pos, rot, target; // rot = degrees {pitch, yaw, roll}; target = point to look at
    std::optional<float> fov;
    std::optional<float> focus, aperture; // m (0 = autofocus); f-number (0 = everything sharp)
};

struct RenderStats {
    uint32_t draws = 0, culled = 0, shadowDraws = 0;  // instances
    uint32_t tiny = 0;                                 // skipped: smaller than a few pixels on screen
    float prepareMs = 0;                               // CPU: culling, LODs, batching, terrain selection
    uint32_t batches = 0, shadowBatches = 0;           // GPU draw calls (instances of the same mesh + material share one)
    uint32_t terrainPatches = 0;                       // visible terrain patches (one instanced draw)
    uint64_t terrainTriangles = 0;
    uint64_t triangles = 0;
    uint32_t lodHistogram[4] = {};
    int mainLight = 0;   // 0 sun, 1 moon
    bool shadows = false;
};

// Frustum planes (left, right, bottom, top, near) from a reverse-Z infinite projection. Far is infinite.
struct Frustum {
    float4 planes[5];
    explicit Frustum(const float4x4& m) {
        auto row = [&](int r) { return float4{m.m[0][r], m.m[1][r], m.m[2][r], m.m[3][r]}; };
        float4 r0 = row(0), r1 = row(1), r2 = row(2), r3 = row(3);
        auto add = [](float4 a, float4 b, float s) { return float4{a.x + b.x * s, a.y + b.y * s, a.z + b.z * s, a.w + b.w * s}; };
        planes[0] = add(r3, r0, 1);
        planes[1] = add(r3, r0, -1);
        planes[2] = add(r3, r1, 1);
        planes[3] = add(r3, r1, -1);
        planes[4] = add(r3, r2, -1); // reverse-Z: near plane is z_ndc = 1
        for (auto& p : planes) {
            float l = length(p.xyz());
            p = {p.x / l, p.y / l, p.z / l, p.w / l};
        }
    }
    bool visible(float3 c, float r) const {
        for (auto& p : planes)
            if (dot(p.xyz(), c) + p.w < -r) return false;
        return true;
    }
};

class Renderer {
public:
    Renderer(rhi::Device* device, Assets* assets, std::filesystem::path shaderDir, std::filesystem::path cacheDir,
             std::filesystem::path slangc);
    ~Renderer();

    bool loadShaders();                                       // (re)compile all pipelines; keeps old ones on failure
    // Last loadShaders: Slang files read from the cook cache / compiled, and how long it all took.
    uint32_t shadersCached() const { return shadersCached_; }
    uint32_t shadersBuilt() const { return shadersBuilt_; }
    float shaderMs() const { return shaderMs_; }
    bool isShaderFile(const std::filesystem::path& p) const;  // true if p is one of ours

    void setWindowSize(uint32_t pixelW, uint32_t pixelH);
    // Prepares the frame (camera, culling, LODs, asset loads, stats) and, if `present`, draws it to the window.
    // Pass present = false when the window is minimized so engine state still advances.
    // `gameUi` (engine/ui's documents) is drawn on the tonemapped image, then `ui` (an ImDrawData*: the editor).
    void renderFrame(World& world, float time, bool present = true, void* ui = nullptr, const UiFrame* gameUi = nullptr);
    // Render the world off-screen at the requested size; returns tightly packed RGB8. `gameUi` is drawn over it.
    bool capture(World& world, float time, uint32_t width, uint32_t height, std::vector<uint8_t>& rgb,
                 const CaptureCamera* camera = nullptr, std::optional<DebugView> view = std::nullopt,
                 bool profile = false, const UiFrame* gameUi = nullptr);

    // Textures for the game UI (RGBA8, premultiplied): an id for UiDraw::texture, 0 on failure.
    uint32_t createUiTexture(uint32_t width, uint32_t height, const void* rgba);
    void destroyUiTexture(uint32_t id);

    static View cameraView(World& world, float aspect, uint32_t heightPx, const CaptureCamera* override = nullptr);
    // Remember the scene camera and model transforms now; the next capture with the scene camera, one simulation
    // step later (world.simTicks + 1), shows the motion between them as motion blur (the play tool calls this).
    void markMotion(World& world);

    // Settings as JSON: {"scale": 0.67, "upscaler": true, "view": "lit"}. Returns "" or an error.
    std::string applySettings(const nlohmann::json& j);
    nlohmann::json settingsJson() const;
    std::string upscalerStatus() const; // e.g. MetalFX 1715x965 -> 2560x1440
    std::string giStatus() const;       // e.g. "gi hardware ray tracing | 2 cascades of 32x12x32 probes ..."
    std::string reflStatus() const;     // e.g. "reflections ray traced | 858x483 rays, roughness < 0.5"
    std::string weatherStatus(const Environment& env) const; // e.g. "weather rain | clouds 0.96, rain 0.60, ..."
    std::string waterStatus() const;    // e.g. "water 1 body (1 simulated, 0.40 ms cpu), 1 drawn | ..."; "" without water

    const std::string& shaderStatus() const { return shaderStatus_; }
    const RenderStats& stats() const { return stats_; }
    const View& lastView() const { return lastView_; }
    float lastCaptureGpuMs() const { return captureGpuMs_; } // GPU time of the final capture frame
    const std::vector<std::pair<std::string, float>>& lastCaptureProfile() const { return captureProfile_; }
    const RenderStats& lastCaptureStats() const { return captureStats_; }

    static constexpr uint32_t kShadowTile = 2048; // per cascade; the atlas is 2x2 tiles

private:
    struct DrawItem {
        uint64_t key;    // stable per entity + node, for last frame's transform
        const Model* model;
        const GpuMaterial* material;
        uint32_t part, lod;
        bool doubleSided, cutout;
        float3 center;
        float radius;
        DrawConstants constants;
        bool castsShadow = true;
    };
    // Everything decided on the CPU for one view.
    struct FramePlan {
        std::vector<DrawItem> items;
        std::vector<uint32_t> visible;               // indices into items, camera frustum
        std::vector<uint32_t> casters[kCascades];    // indices into items, per cascade
        std::vector<float4x4> joints;               // skinning matrices of animated entities (mesh.slang buffer 7)
        std::vector<uint32_t> rainCasters;           // indices into items: above the rain box (rain occlusion)
        float4x4 rainOccViewProj;                    // top-down projection of the rain occlusion map
        CascadeSet cascades;
        RenderStats stats;
        std::shared_ptr<const TerrainData> terrain;  // kept alive for the frame
        TerrainConstants terrainConstants{};
        std::vector<float4> terrainPatches;            // camera view
        std::vector<float4> terrainCasters[kCascades];
        uint32_t keepCascades = 0; // bitmask: tiles kept from an earlier frame (not cleared or redrawn)
        std::vector<GiCandidate> giCands; // drawables near the GI anchor (the camera)
    };
    // Size-dependent render targets plus exposure state for one output (the window or captures).
    struct Targets {
        uint32_t w = 0, h = 0;          // output size
        uint32_t inW = 0, inH = 0;      // internal (render) size
        Upscaler mode = Upscaler::Off;  // jitter + temporal upscaling when not Off
        rhi::TextureHandle hdr, depth, motion, lum;
        rhi::TextureHandle hdrOut;      // MetalFX output
        rhi::TextureHandle history[2];  // TAAU output, ping-pong (the current one is this frame's image)
        int historyCur = 0;
        uint32_t framesSinceReset = 0;
        std::unique_ptr<rhi::TemporalUpscaler> upscaler;
        std::string upscalerError;
        uint32_t jitterIndex = 0;
        float jitterX = 0, jitterY = 0;
        bool hasHistory = false;
        float4x4 prevViewProj;
        float3 prevPos, prevForward;
        std::unordered_map<uint64_t, float4x4> prevModels, curModels;
        std::vector<rhi::TextureHandle> bloomDown, bloomUp;
        std::vector<std::pair<uint32_t, uint32_t>> bloomSize;
        rhi::TextureHandle exposure[2];
        // Reflections (reflections.cpp): scene-pass outputs, half-resolution ray results, resolved history.
        rhi::TextureHandle reflSurface, reflWeight, reflTrace, reflHistory[2];
        int reflCur = 0;
        bool reflValid = false; // reflHistory[reflCur] holds last frame's result
        // Weather (weather.cpp): quarter-resolution clouds, half-resolution fog rays, resolved fog.
        rhi::TextureHandle cloudTrace, cloudHistory[2], fogTrace, fogHistory[2];
        int cloudCur = 0, fogCur = 0;
        bool cloudValid = false, fogValid = false;
        // Water (water.cpp): the scene before the water surfaces, to look through them.
        rhi::TextureHandle waterColor, waterDepth;
        // Lens (lens.cpp): output-resolution results, half-resolution depth of field, motion blur tiles, focus.
        rhi::TextureHandle lens[2], dofHalf, dofBlur, dofTiles, mbRows, mbTiles, mbNeighbor, focus[2];
        uint32_t mbTile = 0, dofW = 0, dofH = 0;
        bool taaStill = false; // captures: TAA ignores motion (its history is of a still frame)
        int current = 0;    // exposure[current] is written this frame; the other one is last frame's
        bool fresh = true;  // no exposure history yet: adapt instantly
        const char* name = "";
    };
    // One shader file's pipelines; replaced together so a bad edit never leaves a mix.
    struct PipelineSet {
        std::vector<rhi::PipelineHandle> handles;
        rhi::PipelineHandle operator[](size_t i) const { return i < handles.size() ? handles[i] : rhi::PipelineHandle{}; }
    };

    FramePlan prepare(World& world, const View& view);
    void ensureTargets(Targets& t, uint32_t w, uint32_t h, Upscaler mode);
    void destroyTargets(Targets& t);
    FrameConstants frameConstants(const Environment& env, const View& view, const FramePlan& plan, const Targets& t,
                                  float time, float dt, bool instant) const;
    void encode(rhi::CommandList* cmd, const Environment& env, const View& view, const FramePlan& plan, Targets& t,
                rhi::TextureHandle output, float time, float dt, bool instant, DebugView debug);
    void bindCommon(rhi::CommandList* cmd, const FrameConstants& fc, const Targets& t, rhi::TextureHandle exclude = {});
    // Draws a fullscreen triangle into `target`; `inputs` binds (texture slot, texture) pairs after the common ones.
    void fullscreenPass(rhi::CommandList* cmd, rhi::PipelineHandle p, rhi::TextureHandle target, const FrameConstants& fc,
                        const Targets& t, const PassConstants* pass = nullptr,
                        std::initializer_list<std::pair<uint32_t, rhi::TextureHandle>> inputs = {});
    void fullscreenPass(rhi::CommandList* cmd, rhi::PipelineHandle p, rhi::TextureHandle target, const FrameConstants& fc,
                        const Targets& t, const void* data, size_t size,
                        std::initializer_list<std::pair<uint32_t, rhi::TextureHandle>> inputs);
    // Draws `list` (sorted by batch key in prepare) as instanced runs. `fix` edits each instance's constants;
    // `onRun` is called before each run's draw call (pipeline changes).
    void drawRuns(rhi::CommandList* cmd, const FramePlan& plan, const std::vector<uint32_t>& list, bool shadow,
                  const std::function<void(const DrawItem&, DrawConstants&)>& fix,
                  const std::function<void(const DrawItem&)>& onRun);
    void drawScene(rhi::CommandList* cmd, const FramePlan& plan, Targets& t, bool wireframe);
    bool loadSet(const char* file, PipelineSet& set, const std::vector<rhi::GraphicsPipelineDesc>& descs);
    void destroySet(PipelineSet& set);

    // Probe GI (gi.cpp). giPass_: what the next encode does with the probes (0 nothing, 1 this frame's budget,
    // 2 update every probe several times: captures converge before they are taken).
    GiState gi_;
    GiConstants giConstants_{};
    PipelineSet giSet_, giRtSet_;
    int giPass_ = 0;
    void giUpdate(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, const Targets& t, float3 anchor,
                  const Environment& env, int iterations);
    void giScene(const FramePlan& plan, bool hardware);
    rhi::AccelHandle skinnedBlas(const FramePlan& plan, const GiCandidate& c, bool refit,
                                 std::vector<rhi::BlasRefit>& refits);
    // Animated characters posed in the ray tracing scene: within kSkinnedNear m of the camera every frame, out to
    // kSkinnedFar every other frame, at most kMaxSkinnedRefits a frame; further ones use their model's rest pose.
    static constexpr uint32_t kMaxSkinnedRefits = 48;
    static constexpr float kSkinnedNear = 12.f, kSkinnedFar = 40.f;
    void giSchedule(float3 anchor, uint32_t budget, bool all);
    void giBind(rhi::CommandList* cmd);
    // Binds what ray hit shading needs (gi_common + gi_trace_common + gi_rt_common, in that order) from buffer slot
    // `buf` and texture slot `tex` on. For other tracers that reuse the GI scene (reflections).
    void giBindTrace(rhi::CommandList* cmd, const FramePlan& plan, uint32_t buf, uint32_t tex);
    void giDestroy();

    // Reflections (reflections.cpp). reflMode_ is what this frame does, decided before the scene pass.
    PipelineSet reflSet_, reflRtSet_;
    ReflMode reflMode_ = ReflMode::Off;
    std::string reflNote_; // why the requested mode is not running, for status
    uint32_t reflTraceW_ = 0, reflTraceH_ = 0;
    ReflMode reflectMode(DebugView debug) const;
    void reflectPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t, bool cut);

    // Clouds, volumetric fog and rain (weather.cpp).
    PipelineSet cloudSet_, fogSet_, rainSet_;
    rhi::TextureHandle cloudShape_, cloudDetail_, cloudShadow_, rainOcclusion_;
    rhi::BufferHandle zeroBuffer_; // bound for models without a skin stream (buffer 6) and when nothing animates (7)
    uint32_t rainCovers_ = 0; // objects in last frame's rain occlusion map (status)
    void rainOcclusionPass(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan);
    double cloudDriftX_ = 0, cloudDriftZ_ = 0; // meters the clouds have moved with the wind
    void weatherInit();
    void weatherDestroy();
    bool weatherShaders(std::vector<std::string>& failed);
    void weatherConstants(FrameConstants& fc, const Environment& env, const View& view, float dt, DebugView debug);
    rhi::TextureHandle cloudShadowTexture() const;
    rhi::TextureHandle cloudsTexture(const Targets& t) const;
    void bindCloudNoise(rhi::CommandList* cmd);
    void cloudPasses(rhi::CommandList* cmd, const FrameConstants& fc, Targets& t, bool cut);
    void fogPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t, bool cut);
    void rainPass(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, const Environment& env,
                  Targets& t, float time);

    // Water surfaces (water.cpp): wave textures per drawn body, the passes.
    struct WaterGpu {
        rhi::TextureHandle waves;
        uint64_t entity = 0;
        uint32_t serial = 0;
    };
    std::vector<WaterGpu> waterGpu_;
    PipelineSet waterSet_;
    uint32_t waterDrawn_ = 0, waterPatches_ = 0;
    rhi::BufferHandle waterIndices_;
    rhi::SamplerHandle waterSampler_;
    void waterDestroy();
    bool waterShaders(std::vector<std::string>& failed);
    void waterConstants(FrameConstants& fc, const View& view, float time);
    void waterPasses(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, Targets& t, const View& view);
    void underwaterPass(rhi::CommandList* cmd, const FrameConstants& fc, Targets& t);

    // Dear ImGui overlay (ui_draw.cpp): textures it asked for, and the draw.
    void drawUi(rhi::CommandList* cmd, void* drawData, rhi::TextureHandle target);
    void updateUiTextures(void* drawData);
    std::vector<rhi::TextureHandle> uiTextures_;
    PipelineSet uiSet_;
    // Game UI (game_ui_draw.cpp).
    void drawGameUi(rhi::CommandList* cmd, const UiFrame& frame, rhi::TextureHandle target, uint32_t w, uint32_t h);
    std::vector<rhi::TextureHandle> gameUiTextures_;
    PipelineSet gameUiSet_;

    rhi::Device* device_;
    Assets* assets_;
    std::filesystem::path shaderDir_;
    ShaderCompiler compiler_;
    uint32_t shadersCached_ = 0, shadersBuilt_ = 0;
    float shaderMs_ = 0;
    PipelineSet meshSet_, atmoSet_, postSet_;
    // Lens effects (lens.cpp): depth of field and motion blur on the upscaled image. Returns the image to go on with.
    PipelineSet lensSet_;
    rhi::TextureHandle lensPasses(rhi::CommandList* cmd, const FrameConstants& fc, const View& view, Targets& t,
                                  rhi::TextureHandle scene, bool cut, bool instant, float dt);
    void createLensTargets(Targets& t);
    // Motion for the next capture (markMotion): the camera and model transforms one step before.
    struct MotionMark {
        bool valid = false;
        uint64_t tick = 0;
        float4x4 view;
        float fovY = 1, nearZ = 0.1f;
        float3 pos, forward;
        std::unordered_map<uint64_t, float4x4> models;
    } mark_;

    // View-independent textures.
    rhi::TextureHandle transmittance_, multiScatter_, skyView_, panorama_, irradiance_, shadowAtlas_;
    rhi::SamplerHandle linearClamp_, latLong_, shadowCmp_;
    bool lutsDirty_ = true;
    float lutHaze_ = -1;

    Targets window_, capture_;
    rhi::TextureHandle captureColor_;
    uint32_t captureW_ = 0, captureH_ = 0;
    uint32_t windowW_ = 0, windowH_ = 0;
    float lastTime_ = -1;
    uint64_t frameIndex_ = 0;

    RenderSettings settings_;
    float upscaleMin_ = 0, upscaleMax_ = 0;
    float captureGpuMs_ = 0;
    std::vector<std::pair<std::string, float>> captureProfile_; // per-pass GPU ms of the last profiled capture
    RenderStats captureStats_;
    std::string shaderStatus_ = "not loaded";
    RenderStats stats_;
    View lastView_;

    // Terrain GPU data (heights R32F for vertices, normals RGBA8 for shading), rebuilt when the terrain changes.
    uint64_t terrainRevision_ = 0;
    size_t candHint_ = 0; // drawable entities last frame (reserve)
    const void* queryWorld_ = nullptr;
    flecs::query<const Transform, const Primitive, const Material*> primQuery_;
    flecs::query<const Transform, const ModelRef, const Material*, const Animator*> modelQuery_;
    // The two far shadow cascades render on alternate window frames; the other keeps its tile and matrix.
    CascadeSet shadowCache_;
    bool shadowCacheValid_ = false;
    rhi::TextureHandle terrainHeight_, terrainNormal_;
    void ensureTerrainGpu(const TerrainData& t);
    void drawTerrain(rhi::CommandList* cmd, const FramePlan& plan, const std::vector<float4>& patches, int cascade); // -1 = main view
};

} // namespace kairn
