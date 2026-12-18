#pragma once
// Terrain: one square heightfield per world, from procedural noise or a heightmap image, with flattened areas.
// TerrainDesc is the text-facing settings (parsed in world/props.cpp); TerrainData is the built, immutable result
// that the renderer, physics and scripts read. Rebuilding produces a new TerrainData (shared_ptr swap).
#include "core/math.h"
#include "world/body.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kairn {

struct TerrainFlat {
    float2 pos;           // world x, z
    float radius = 20;    // fully flat inside
    float falloff = 20;   // blend back to the natural height over this distance
    float height = 0;     // used when hasHeight
    bool hasHeight = false; // false = the natural height at pos
    bool operator==(const TerrainFlat&) const = default;
};

struct TerrainMaterial {
    float3 grass{0.075f, 0.12f, 0.035f};
    float3 dry{0.20f, 0.17f, 0.08f};
    float3 rock{0.24f, 0.22f, 0.20f};
    float3 dirt{0.16f, 0.11f, 0.07f};
    float3 snow{0.80f, 0.82f, 0.85f};
    float snowLine = 1e9f;   // meters above sea level (y); default: no snow
    float rockSlope = 35;    // degrees: steeper is rock
    bool operator==(const TerrainMaterial&) const = default;
};

// Models placed procedurally on the terrain (trees, rocks, grass clumps), generated per streamed cell.
struct ScatterRule {
    std::string model;            // project-relative path
    float density = 1;            // instances per 100 m² before the filters below
    float2 scale{0.8f, 1.2f};     // uniform scale range
    float slopeMax = 30;          // degrees
    float2 heightRange{-1e9f, 1e9f}; // world y range
    float cluster = 0.5f;         // 0 = even spread, 1 = tight groups with clearings
    bool align = false;           // tilt to the slope (rocks); otherwise upright (trees)
    float sink = 0;               // meters pushed into the ground
    uint32_t seed = 0;
    std::optional<Body> body;     // collision for each instance (e.g. a capsule trunk)
    bool operator==(const ScatterRule&) const = default;
};

struct TerrainDesc {
    float size = 2048;       // meters, square
    float spacing = 1;       // meters between height samples; size / spacing must be a power of two (64..4096)
    float2 center;           // world x, z of the middle
    float base = 0;          // y of the lowest possible point
    float height = 150;      // relief: meters from lowest to highest
    uint32_t seed = 1;
    float featureSize = 800; // meters: wavelength of the largest hills
    float mountains = 0.5f;  // 0 rolling hills .. 1 sharp ridges
    std::string heightmap;   // optional image (16-bit or 8-bit PNG, grayscale), project-relative; replaces noise
    std::vector<TerrainFlat> flats;
    TerrainMaterial material;
    std::vector<ScatterRule> scatter;
    bool collision = true;

    uint32_t cells() const { return (uint32_t)std::lround(size / spacing); }
    bool operator==(const TerrainDesc&) const = default;
    // True if both produce the same heights (material, scatter and collision don't matter).
    bool sameHeights(const TerrainDesc& o) const {
        return size == o.size && spacing == o.spacing && center == o.center && base == o.base && height == o.height &&
               seed == o.seed && featureSize == o.featureSize && mountains == o.mountains && heightmap == o.heightmap &&
               flats == o.flats;
    }
};

struct TerrainData {
    TerrainDesc desc;
    uint32_t n = 0;            // samples per side (cells + 1)
    float2 origin;             // world x, z of sample (0, 0)
    std::vector<float> heights; // n * n, row-major by z then x, absolute y
    float minHeight = 0, maxHeight = 0;
    // Min/max height per quadtree node, level 0 = leaf nodes of kLeafCells cells; level k has (cells/leaf >> k)^2.
    static constexpr uint32_t kLeafCells = 32;
    std::vector<std::vector<float2>> nodeMinMax;
    uint32_t levels = 0;
    // Road shoulders: n * n, 0 = no road nearby, 255 = road or shoulder (painted by the shader; no scatter where > 0).
    std::vector<uint8_t> roadMask;
    uint64_t revision = 0;
    bool fromCook = false; // the noise heights came from the cook cache

    float sample(int x, int z) const; // clamped
    // Bilinear height at world x, z (clamped to the edge). Matches the rendered and physics surface.
    float heightAt(float x, float z) const;
    float3 normalAt(float x, float z) const;
    bool contains(float x, float z) const;
    float2 nodeRange(uint32_t level, uint32_t nx, uint32_t nz) const;
    uint8_t roadMaskAt(float x, float z) const; // nearest sample; 0 without roads
};

// Smooth noise in about [-1, 1] (same generator as the terrain), for scatter clustering and similar.
float terrainNoise(float x, float z, uint32_t seed);

// Validates the settings; returns an error message or "".
std::string validateTerrain(const TerrainDesc& d);
// Builds heights (uses the job pool). `projectDir` resolves the heightmap path. On error returns null and sets err.
// Roads (optional) are carved in after the flat areas; their meshes go to `roadsOut`.
std::shared_ptr<TerrainData> buildTerrain(const TerrainDesc& d, const std::filesystem::path& projectDir,
                                          std::string& err, const std::vector<struct RoadDesc>* roads = nullptr,
                                          struct RoadBuild* roadsOut = nullptr);

} // namespace kairn
