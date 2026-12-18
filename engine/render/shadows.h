#pragma once
// Cascaded shadow maps for the main directional light (sun or moon).
// Cascades are bounding spheres of slices of the view frustum, so their size never changes as the camera
// turns, and their centers snap to whole shadow texels, so shadow edges don't shimmer when it moves.
#include "core/math.h"

namespace kairn {

constexpr int kCascades = 4;

struct Cascade {
    float4x4 viewProj;   // world -> shadow clip space (reverse-Z: 1 = nearest the light)
    float3 axisX, axisY, axisZ; // light space basis (axisZ points toward the light)
    float3 centerLS;     // snapped sphere center in light space
    float radius = 0;    // sphere radius (m)
    float back = 0;      // extra depth toward the light to catch tall casters outside the sphere (m)
    float split = 0;     // far view depth of this cascade (m)
    float texel = 0;     // world size of one shadow texel (m)

    bool casterVisible(float3 center, float r) const;
};

struct CascadeSet {
    Cascade c[kCascades];
};

// near/far: view-depth range covered; aspect: width / height; lightDir points toward the light.
CascadeSet computeCascades(float3 camPos, float3 camForward, float fovY, float aspect, float nearZ, float shadowDistance,
                           float3 lightDir, uint32_t tileResolution);

} // namespace kairn
