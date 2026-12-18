#pragma once
// Roads: named splines (scene section "roads"). Building them flattens a smoothed, grade-limited road bed into the
// terrain with banked sides, paints the shoulders (TerrainData::roadMask, which also keeps scatter off the road) and
// generates ribbon meshes in chunks, with lane markings drawn procedurally (mesh.slang, shading modes 1-2).
#include "assets/model.h"
#include "core/math.h"

#include <string>
#include <vector>

namespace kairn {

struct TerrainData;

enum class RoadSurface : uint8_t { Asphalt, Dirt };

struct RoadDesc {
    std::string name;
    std::vector<float2> points; // world x, z; the road passes through every point (Catmull-Rom)
    float width = 7;            // meters, curb to curb
    RoadSurface surface = RoadSurface::Asphalt;
    bool operator==(const RoadDesc&) const = default;
};

struct RoadChunk {
    std::string name; // generated model name, "#road/<road>/<i>"
    float3 origin;    // entity position; mesh vertices are relative to it
    ModelData mesh;
};

struct RoadBuild {
    std::vector<RoadChunk> chunks;
    float lengthKm = 0;
};

// The road's centre line (x, z) sampled every ~2 m: the same curve the road mesh follows.
std::vector<float2> roadCenterline(const RoadDesc& road);

// Order in which roads are built: wider roads first (they win at junctions), then by name.
std::vector<RoadDesc> sortedRoads(std::vector<RoadDesc> roads);
// Flattens `t` under the roads and fills t->roadMask (if t is not null; otherwise roads lie at y = 0) and returns the
// meshes. Runs on any thread.
RoadBuild buildRoads(const std::vector<RoadDesc>& roads, TerrainData* t);

} // namespace kairn
