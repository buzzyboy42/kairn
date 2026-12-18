// Built-in primitive meshes (unit sized, centered at the origin) and shared mesh helpers.
#include "assets/model.h"

#include <cmath>

namespace kairn {

void generateNormals(PartData& part) {
    std::vector<float3> acc(part.vertices.size());
    for (size_t i = 0; i + 2 < part.indices.size(); i += 3) {
        uint32_t a = part.indices[i], b = part.indices[i + 1], c = part.indices[i + 2];
        auto P = [&](uint32_t k) { return float3{part.vertices[k].pos[0], part.vertices[k].pos[1], part.vertices[k].pos[2]}; };
        float3 n = cross(P(b) - P(a), P(c) - P(a)); // area weighted
        acc[a] += n; acc[b] += n; acc[c] += n;
    }
    for (size_t i = 0; i < acc.size(); ++i) {
        float3 n = normalize(acc[i]);
        part.vertices[i].normal[0] = n.x;
        part.vertices[i].normal[1] = n.y;
        part.vertices[i].normal[2] = n.z;
    }
}

namespace {

Vertex vtx(float3 p, float3 n, float u, float v) {
    Vertex o{};
    o.pos[0] = p.x; o.pos[1] = p.y; o.pos[2] = p.z;
    o.normal[0] = n.x; o.normal[1] = n.y; o.normal[2] = n.z;
    o.uv[0] = u; o.uv[1] = v;
    return o; // tangent.w = 0: primitives have no normal maps; the shader derives a frame if needed
}

PartData cube() {
    PartData p;
    // normal, u axis, v axis with cross(u, v) == normal so quads wind counter-clockwise from outside.
    const float3 faces[6][3] = {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
                                {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
                                {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}};
    const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (auto& f : faces) {
        uint32_t base = (uint32_t)p.vertices.size();
        for (auto& c : corners) {
            float3 pos = f[0] * 0.5f + f[1] * (c[0] * 0.5f) + f[2] * (c[1] * 0.5f);
            p.vertices.push_back(vtx(pos, f[0], (c[0] + 1) * 0.5f, 1 - (c[1] + 1) * 0.5f));
        }
        for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) p.indices.push_back(base + i);
    }
    return p;
}

PartData sphere() {
    PartData p;
    const int rings = 32, segs = 64;
    for (int i = 0; i <= rings; ++i) {
        float th = kPi * i / rings;
        for (int j = 0; j <= segs; ++j) {
            float ph = 2 * kPi * j / segs;
            float3 n{std::sin(th) * std::sin(ph), std::cos(th), std::sin(th) * std::cos(ph)};
            p.vertices.push_back(vtx(n * 0.5f, n, (float)j / segs, (float)i / rings));
        }
    }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < segs; ++j) {
            uint32_t a = i * (segs + 1) + j, b = a + segs + 1, c = a + 1, d = b + 1;
            for (uint32_t k : {a, b, c, b, d, c}) p.indices.push_back(k);
        }
    return p;
}

PartData plane() {
    PartData p;
    const float3 n{0, 1, 0};
    p.vertices = {vtx({-0.5f, 0, -0.5f}, n, 0, 0), vtx({-0.5f, 0, 0.5f}, n, 0, 1), vtx({0.5f, 0, 0.5f}, n, 1, 1),
                  vtx({0.5f, 0, -0.5f}, n, 1, 0)};
    p.indices = {0, 1, 2, 0, 2, 3};
    return p;
}

} // namespace

ModelData makePrimitive(int kind) {
    ModelData m;
    m.parts.push_back(kind == 0 ? cube() : kind == 1 ? sphere() : plane());
    m.nodes.push_back({0, float4x4{}});
    m.materials.push_back(MaterialData{.metallic = 0, .roughness = 0.5f});
    return m;
}

} // namespace kairn
