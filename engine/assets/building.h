#pragma once
// Footprint buildings: a polygon extruded into walls with procedural windows (mesh.slang shading 3) and a flat or
// gable roof. The mesh is generated from the `building` prop; identical buildings share one mesh (and draw
// instanced), named by a hash of the parameters.
#include "assets/model.h"
#include "core/math.h"

#include <string>
#include <vector>

namespace kairn {

enum class RoofKind : uint8_t { Flat, Gable };

struct BuildingDesc {
    std::vector<float2> footprint; // local x, z (meters), either winding; origin is the base of the building
    uint32_t floors = 2;
    float floorHeight = 3.2f;
    RoofKind roof = RoofKind::Flat;
    float3 color{0.72f, 0.68f, 0.6f};
    float3 roofColor{0.3f, 0.29f, 0.28f};
    bool windows = true;
    bool operator==(const BuildingDesc&) const = default;
    uint64_t hash() const;
    std::string modelName() const; // "#bld/<hash>"
};

// Checks the footprint (3+ points, no zero-length edges, non-zero area); returns an error or "".
std::string validateBuilding(const BuildingDesc& b);
// Walls start 1.5 m below the origin (a plinth that hides sloping ground).
ModelData buildBuildingMesh(const BuildingDesc& b);

} // namespace kairn
