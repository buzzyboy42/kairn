#pragma once
// Probe global illumination (DDGI) state: the GPU scene the probe rays trace (one bottom-level acceleration structure
// per model, one for the terrain, a top level per frame) and the probe volume around the camera. The passes are in
// gi.cpp (Renderer members), the shaders in shaders/gi*.slang. See docs/lighting.md.
#include "core/math.h"
#include "render/frame_constants.h"
#include "rhi/rhi.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace kairn {

struct Model;
struct Material;

enum class GiMode : int { Auto, Hardware, Software, Off };

struct GiSettings {
    GiMode mode = GiMode::Auto;
    uint32_t probesPerFrame = 768; // window frames; the rest of the volume follows round-robin
    float hysteresis = 0.93f;       // how much of the old value each update keeps
};

struct GiInt3 {
    int x = 0, y = 0, z = 0;
};

// Per-instance data the rays read (shaders/gi_trace_common.slang GiInstance).
struct GiInstanceGpu {
    uint32_t triBase, flags, tint, pad;
    float4 emissive;
};
struct GiBoxGpu {
    float4 r0, r1, r2;
    uint32_t instance, albedo, pad0, pad1;
};
// Pipelines in shaders/gi.slang (the hardware tracer is alone in gi_rt.slang).
enum GiPipe { kGiIrradiance, kGiDistance, kGiReset, kGiTraceSoftware };

constexpr uint32_t kGiTerrain = 1, kGiTwoSided = 2, kGiTintReplace = 4, kGiTintMultiply = 8;

// A drawable near the camera, gathered by Renderer::prepare for the GI scene.
struct GiCandidate {
    const Model* model;
    float4x4 world;
    float4 tint;     // entity Material color (w unused)
    float3 emissive;
    uint32_t tintMode; // 0, kGiTintReplace (primitives), kGiTintMultiply (models)
    uint64_t entity = 0;
    int32_t joints = -1; // animated: first joint matrix in FramePlan::joints (this frame's pose)
};

struct GiState {
    static constexpr int kMaxCascades = 3;
    static constexpr uint32_t kRays = 64, kTraceRows = 4096;
    static constexpr int kIrrTile = 8, kDistTile = 10;

    // Volume layout (fixed for now; probes per axis and the spacing of each cascade).
    GiInt3 dims{32, 12, 32};
    int cascades = 2;
    float spacing[kMaxCascades] = {2.5f, 10.f, 40.f};

    // GPU resources.
    rhi::TextureHandle irradiance, distance, trace;
    rhi::AccelHandle tlas;
    uint64_t tlasHash = 0, tlasBuilds = 0;
    size_t tlasCount = 0;
    rhi::BufferHandle triangles; // per-triangle records (normal, albedo) of every model + the terrain
    bool trianglesDirty = false;
    std::vector<uint32_t> triCpu; // 2 words per triangle
    std::vector<GiInstanceGpu> instanceData; // this frame's instances, indexed by TLAS user id
    uint32_t deadTriangles = 0;

    struct ModelEntry {
        uint64_t serial = 0;
        rhi::AccelHandle blas;
        uint32_t triBase = 0, triCount = 0;
        bool twoSided = false;
        uint32_t albedo = 0; // mean, RGBA8 (software boxes)
        float3 boundsMin, boundsMax;
    };
    std::unordered_map<const Model*, ModelEntry> models;
    // Animated characters: their own bottom level, refit to the current pose every frame (same triangles, in the
    // same order, as their model's, so the model's triangle records still apply).
    struct SkinnedEntry {
        const Model* model = nullptr;
        uint64_t serial = 0, lastFrame = 0;
        rhi::AccelHandle blas;
    };
    std::unordered_map<uint64_t, SkinnedEntry> skinned; // by entity
    uint64_t frame = 0;
    uint32_t lastSkinned = 0;
    std::vector<float3> skinScratch;
    uint64_t assetsGeneration = 0;
    rhi::AccelHandle terrainBlas;
    uint64_t terrainRevision = 0;
    uint32_t terrainTriBase = 0, terrainTriCount = 0;

    // Probe scheduling (CPU). A probe is addressed by its storage index within a cascade.
    struct Cascade {
        GiInt3 origin; // grid coordinate of the first probe
        bool valid = false;
        std::vector<uint8_t> needFirst; // traced since it entered the volume? (1 = not yet)
        std::vector<uint32_t> firstQueue;
        uint32_t cursor = 0;
    };
    Cascade cascade[kMaxCascades];
    std::vector<uint32_t> entries; // 4 words per probe: cascade, storage index, flags, 0
    std::vector<uint32_t> resets;
    uint64_t updates = 0;
    float3 lastLight{0, 0, 0};
    float lastAmbient = -1, lastSunIntensity = -1;
    int fastFrames = 0; // lighting changed: low hysteresis for a while

    // Last frame, for status.
    bool active = false;
    bool hardware = false;
    std::string status = "off";
    uint32_t lastInstances = 0, lastProbes = 0, lastBoxes = 0;
    uint64_t blasTriangles = 0;
    std::string hwError; // why the hardware tracer is unavailable
};

} // namespace kairn
