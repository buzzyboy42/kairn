#include "render/shadows.h"

namespace kairn {

bool Cascade::casterVisible(float3 p, float r) const {
    float x = dot(p, axisX), y = dot(p, axisY), z = dot(p, axisZ);
    return std::abs(x - centerLS.x) <= radius + r && std::abs(y - centerLS.y) <= radius + r &&
           z <= centerLS.z + radius + back + r && z >= centerLS.z - radius - r;
}

CascadeSet computeCascades(float3 camPos, float3 fwd, float fovY, float aspect, float nearZ, float shadowDistance,
                           float3 lightDir, uint32_t res) {
    CascadeSet set;
    float tanY = std::tan(fovY * 0.5f), tanX = tanY * aspect;
    float k2 = tanX * tanX + tanY * tanY;

    // Light space basis.
    float3 z = normalize(lightDir);
    float3 up = std::abs(z.y) > 0.99f ? float3{0, 0, 1} : float3{0, 1, 0};
    float3 x = normalize(cross(up, z));
    float3 y = cross(z, x);

    // Practical split scheme: a blend of logarithmic and uniform splits.
    const float lambda = 0.8f;
    float n0 = std::max(nearZ, 0.05f), f0 = std::max(shadowDistance, n0 + 1.f);
    float prev = n0;
    for (int i = 0; i < kCascades; ++i) {
        float t = float(i + 1) / kCascades;
        float logSplit = n0 * std::pow(f0 / n0, t);
        float uniSplit = n0 + (f0 - n0) * t;
        float f = lambda * logSplit + (1 - lambda) * uniSplit;
        float n = prev;
        prev = f;

        // Smallest sphere around the frustum slice [n, f]: its center lies on the view axis.
        float zc = std::min(f, 0.5f * (f + n) * (1 + k2));
        float r = std::sqrt((f - zc) * (f - zc) + f * f * k2);
        r = std::ceil(r * 16.f) / 16.f; // quantize so floating point noise can't change the texel size
        float3 center = camPos + fwd * zc;

        Cascade& c = set.c[i];
        c.axisX = x;
        c.axisY = y;
        c.axisZ = z;
        c.radius = r;
        c.split = f;
        c.texel = 2 * r / res;
        c.back = std::max(200.f, 2 * r);
        float3 ls{dot(center, x), dot(center, y), dot(center, z)};
        ls.x = std::floor(ls.x / c.texel) * c.texel;
        ls.y = std::floor(ls.y / c.texel) * c.texel;
        c.centerLS = ls;

        // Orthographic projection of the light-space box; depth 1 at the side facing the light.
        float l = ls.x - r, rt = ls.x + r, b = ls.y - r, tp = ls.y + r;
        float zNear = ls.z + r + c.back, zFar = ls.z - r;
        float sx = 2 / (rt - l), sy = 2 / (tp - b), sz = 1 / (zNear - zFar);
        float4x4& m = c.viewProj;
        // Rows: clip.x = sx * (p.x_ls) - (rt + l) / (rt - l), etc. Stored column-major: m[col][row].
        m.m[0][0] = x.x * sx; m.m[1][0] = x.y * sx; m.m[2][0] = x.z * sx; m.m[3][0] = -(rt + l) / (rt - l);
        m.m[0][1] = y.x * sy; m.m[1][1] = y.y * sy; m.m[2][1] = y.z * sy; m.m[3][1] = -(tp + b) / (tp - b);
        m.m[0][2] = z.x * sz; m.m[1][2] = z.y * sz; m.m[2][2] = z.z * sz; m.m[3][2] = -zFar * sz;
        m.m[0][3] = 0;        m.m[1][3] = 0;        m.m[2][3] = 0;        m.m[3][3] = 1;
    }
    return set;
}

} // namespace kairn
