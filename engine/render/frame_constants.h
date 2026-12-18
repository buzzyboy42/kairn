#pragma once
// CPU mirrors of shader constant buffers. Keep in sync with shaders/common.slang and shaders/mesh.slang.
// Only float4 / float4x4 members, so layouts match on every backend.
#include "core/math.h"

namespace kairn {

struct FrameConstants {
    float4x4 viewProj;          // jittered when temporal upscaling is on
    float4x4 invViewProj;
    float4x4 viewProjNoJitter;
    float4x4 prevViewProj;      // last frame, unjittered (motion vectors)
    float4x4 cascadeViewProj[4];
    float4 cascadeSplits;
    float4 cascadeTexel;
    float4 cameraPos;
    float4 cameraForward;
    float4 viewport;
    float4 lightDir[2];
    float4 lightIlluminance[2];
    float4 mainLight;
    float4 atmoRadii;
    float4 rayleigh;
    float4 mieScattering;
    float4 mieExtinction;
    float4 ozone;
    float4 atmoParams;
    float4 fog;
    float4 exposureParams;
    float4 post;
    float4 shadowParams;
    float4 debug;               // x debug view (0 = lit), y 1 = raw output (skip exposure and tonemap)
    float4 reflect;             // x 1 = traced reflections composited after the scene pass, y/z roughness fade range
    float4 weather;             // x cloud cover, y rain, z wetness, w lightning flash (0-1)
    float4 clouds;              // x base (world y, m), y thickness (m), zw wind drift (m, x/z)
    float4 cloudShadow;         // xy world xz of the cloud shadow map's corner, z its size (m), w 1 = clouds on
    float4 volFog;              // x volumetric fog range (m, 0 = off), y noise amount, zw wind (m/s)
    // Water (water.slang, water_common.slang): the bodies near the camera, nearest first.
    float4 waterInfo;           // x bodies, y the body the camera is under (-1 = none), z camera depth below it (m), w wave time
    float4 waterRect[4];        // xy center x/z, zw half extent (m)
    float4 waterParams[4];      // x rest level (world y), y clarity (m), z crest height (m), w 1 = ocean
    float4 waterColor[4];       // rgb body colour (linear), w wind (m/s)
    float4 waterTiles[4];       // xyz cascade tile sizes (m)
};
static_assert(sizeof(FrameConstants) == 64 * 8 + 16 * 43);
static_assert(sizeof(FrameConstants) <= 4096, "must fit setData's inline path");

// Reflection passes (shaders/reflect_common.slang ReflConstants).
struct ReflConstants {
    float4 size;   // xy trace size, zw scene (internal) size
    float4 params; // x frame index, y 1 = no history, z screen-space march length (m)
    float4 offset; // xy this frame's scene pixel within each 2x2 block
};

struct DrawConstants {
    float4x4 model, prevModel, normalMatrix;
    float4 baseColor, emissive, material;
    float4 extra; // x normal scale, y shadow cascade, z LOD, w 1 = wireframe overlay
    float4 skin;  // x first joint matrix this frame, y last frame's, z 1 = skinned
};
static_assert(sizeof(DrawConstants) == 272);

// Terrain (mesh.slang buffer 4). Patches are float4(x, z, size, lod) in buffer 3.
constexpr int kTerrainMaxLods = 12;
constexpr uint32_t kTerrainPatchQuads = 32; // quads per patch side (= TerrainData::kLeafCells)
struct TerrainConstants {
    float4 grid;   // x, y world x/z of sample (0, 0); z spacing; w samples per side
    float4 params; // x quads per patch side, y snow line, z cos(rock slope), w shadow cascade (shadow pass)
    float4 grass, dry, rock, dirt, snow; // rgb linear albedo
    float4 morph[kTerrainMaxLods];       // x start, y end distance (m) of the morph to the next coarser LOD
};

// Probe GI (shaders/gi_common.slang).
struct GiConstants {
    float4 cascadeA[3]; // xyz first probe's world position, w spacing (m)
    float4 cascadeB[3]; // xyz first probe's grid coordinate, w distance clamp (m)
    float4 dims;        // xyz probes per axis, w cascades
    float4 atlas;       // xy irradiance atlas size, zw distance atlas size
    float4 params;      // x rays per probe, y storage scale, z normal bias, w view bias (in probe spacings)
    float4 params2;     // x 1 = sample probes, y hysteresis, z backface fraction that disables a probe, w box count
    float4 params3;     // x first row of a probe update draw
    float4x4 rayRotation;
};

struct PassConstants {
    float4 params, params2;
};

} // namespace kairn
