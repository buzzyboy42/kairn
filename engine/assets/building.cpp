#include "assets/building.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace kairn {
namespace {

constexpr float kPlinth = 1.5f;     // walls reach this far below the origin
constexpr float kParapet = 0.6f;    // flat roofs: wall above the roof
constexpr float kPitch = 0.66f;     // gable roofs: rise over run (about 33 degrees)
constexpr float kOverhang = 0.35f;  // gable roofs: eaves beyond the walls
constexpr float kWindowSpacing = 3.f;

float signedArea(const std::vector<float2>& p) {
    double a = 0;
    for (size_t i = 0; i < p.size(); ++i) {
        const float2 &u = p[i], &v = p[(i + 1) % p.size()];
        a += (double)u.x * v.y - (double)v.x * u.y;
    }
    return (float)(a * 0.5);
}

struct Builder {
    PartData part;
    // Adds a triangle facing `out` (winding fixed up so the front face points that way).
    void tri(float3 a, float3 b, float3 c, float2 ua, float2 ub, float2 uc, float3 out) {
        float3 n = cross(b - a, c - a);
        if (dot(n, out) < 0) {
            std::swap(b, c);
            std::swap(ub, uc);
            n = n * -1.f;
        }
        n = normalize(n);
        uint32_t base = (uint32_t)part.vertices.size();
        for (auto [p, uv] : {std::pair{a, ua}, std::pair{b, ub}, std::pair{c, uc}}) {
            Vertex v{};
            v.pos[0] = p.x, v.pos[1] = p.y, v.pos[2] = p.z;
            v.normal[0] = n.x, v.normal[1] = n.y, v.normal[2] = n.z;
            v.uv[0] = uv.x, v.uv[1] = uv.y;
            part.vertices.push_back(v);
        }
        part.indices.insert(part.indices.end(), {base, base + 1, base + 2});
    }
    void quad(float3 a, float3 b, float3 c, float3 d, float2 ua, float2 ub, float2 uc, float2 ud, float3 out) {
        tri(a, b, c, ua, ub, uc, out);
        tri(a, c, d, ua, uc, ud, out);
    }
};

bool pointInTri(float2 p, float2 a, float2 b, float2 c) {
    auto s = [](float2 p1, float2 p2, float2 p3) { return (p1.x - p3.x) * (p2.y - p3.y) - (p2.x - p3.x) * (p1.y - p3.y); };
    float d1 = s(p, a, b), d2 = s(p, b, c), d3 = s(p, c, a);
    bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
    return !(neg && pos);
}

// Ear clipping for a simple polygon with positive signed area.
std::vector<uint32_t> triangulate(const std::vector<float2>& p) {
    std::vector<uint32_t> idx(p.size()), out;
    for (uint32_t i = 0; i < p.size(); ++i) idx[i] = i;
    size_t guard = 0;
    while (idx.size() > 3 && guard++ < p.size() * p.size()) {
        bool clipped = false;
        for (size_t i = 0; i < idx.size(); ++i) {
            uint32_t a = idx[(i + idx.size() - 1) % idx.size()], b = idx[i], c = idx[(i + 1) % idx.size()];
            float cr = (p[b].x - p[a].x) * (p[c].y - p[a].y) - (p[b].y - p[a].y) * (p[c].x - p[a].x);
            if (cr <= 0) continue; // reflex corner
            bool inside = false;
            for (uint32_t k : idx)
                if (k != a && k != b && k != c && pointInTri(p[k], p[a], p[b], p[c])) inside = true;
            if (inside) continue;
            out.insert(out.end(), {a, b, c});
            idx.erase(idx.begin() + i);
            clipped = true;
            break;
        }
        if (!clipped) break; // degenerate; give up on the rest
    }
    if (idx.size() == 3) out.insert(out.end(), {idx[0], idx[1], idx[2]});
    return out;
}

} // namespace

uint64_t BuildingDesc::hash() const {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* d, size_t n) {
        const unsigned char* c = (const unsigned char*)d;
        for (size_t i = 0; i < n; ++i) h = (h ^ c[i]) * 1099511628211ull;
    };
    for (float2 p : footprint) mix(&p, sizeof p);
    mix(&floors, sizeof floors);
    mix(&floorHeight, sizeof floorHeight);
    mix(&roof, sizeof roof);
    mix(&color, sizeof color);
    mix(&roofColor, sizeof roofColor);
    mix(&windows, sizeof windows);
    return h;
}

std::string BuildingDesc::modelName() const { return std::format("#bld/{:016x}", hash()); }

std::string validateBuilding(const BuildingDesc& b) {
    if (b.footprint.size() < 3) return "building footprint needs at least 3 points [[x, z], ...] (or use size: [w, d])";
    for (size_t i = 0; i < b.footprint.size(); ++i)
        if (length(b.footprint[(i + 1) % b.footprint.size()] - b.footprint[i]) < 0.1f)
            return std::format("building footprint point {} repeats the previous one", i + 1);
    float a = std::abs(signedArea(b.footprint));
    if (a < 1.f) return std::format("building footprint area is {:.2f} m²; it must be at least 1", a);
    if (b.floors < 1 || b.floors > 80) return "building floors must be 1 to 80";
    if (b.floorHeight < 2.f || b.floorHeight > 10.f) return "building floor_height must be 2 to 10 m";
    if (b.roof == RoofKind::Gable && b.footprint.size() != 4)
        return std::format("building roof \"gable\" needs a 4-point footprint, got {} points (use size: [w, d], or roof "
                           "\"flat\")", b.footprint.size());
    return "";
}

ModelData buildBuildingMesh(const BuildingDesc& desc) {
    std::vector<float2> fp = desc.footprint;
    if (signedArea(fp) < 0) std::reverse(fp.begin(), fp.end());
    size_t n = fp.size();
    float H = desc.floors * desc.floorHeight;
    bool gable = desc.roof == RoofKind::Gable && n == 4;
    float top = gable ? H : H + kParapet;
    float2 centroid;
    for (float2 p : fp) centroid = centroid + p * (1.f / n);

    Builder walls, roof;
    auto v3 = [](float2 p, float y) { return float3{p.x, y, p.y}; };
    for (size_t i = 0; i < n; ++i) {
        float2 a = fp[i], b = fp[(i + 1) % n];
        float2 e = b - a;
        float len = length(e);
        float3 out{e.y / len, 0, -e.x / len}; // outward for positive area
        // u: window columns (negative = no windows), v: floors (negative below ground).
        float cols = desc.windows && len >= 1.8f ? std::max(1.f, std::round(len / kWindowSpacing)) : -1.f;
        auto uv = [&](float t, float y) { return float2{cols > 0 ? t * cols : -1.f, y / desc.floorHeight}; };
        walls.quad(v3(a, -kPlinth), v3(b, -kPlinth), v3(b, top), v3(a, top), uv(0, -kPlinth), uv(1, -kPlinth), uv(1, top),
                   uv(0, top), out);
    }

    if (gable) {
        // Ridge parallel to the longer pair of edges; gable walls on the short ends.
        int k = length(fp[1] - fp[0]) >= length(fp[2] - fp[1]) ? 0 : 1;
        float2 p0 = fp[k], p1 = fp[(k + 1) % 4], p2 = fp[(k + 2) % 4], p3 = fp[(k + 3) % 4];
        float2 m12 = (p1 + p2) * 0.5f, m30 = (p3 + p0) * 0.5f;
        float halfSpan = length(p2 - p1) * 0.5f;
        float rise = halfSpan * kPitch;
        float3 r1 = v3(m12, H + rise), r0 = v3(m30, H + rise);
        // Gable triangles (wall material, no windows).
        float3 o1 = normalize(v3(m12 - centroid, 0)), o0 = normalize(v3(m30 - centroid, 0));
        walls.tri(v3(p1, H), v3(p2, H), r1, {-1, H / desc.floorHeight}, {-1, H / desc.floorHeight}, {-1, (H + rise) / desc.floorHeight}, o1);
        walls.tri(v3(p3, H), v3(p0, H), r0, {-1, H / desc.floorHeight}, {-1, H / desc.floorHeight}, {-1, (H + rise) / desc.floorHeight}, o0);
        // Roof planes with eaves: each reaches past the walls by the overhang, outward and along the ridge.
        float2 along = (p1 - p0) * (1.f / length(p1 - p0));
        float2 outA = (p0 - m30) * (1.f / length(p0 - m30));
        float ov = kOverhang, eaveY = H - ov * kPitch;
        float3 a3{along.x, 0, along.y};
        float3 rA = r0 - a3 * ov, rB = r1 + a3 * ov; // ridge ends
        float slope = std::sqrt((halfSpan + ov) * (halfSpan + ov) + (rise + ov * kPitch) * (rise + ov * kPitch));
        float L = length(p1 - p0) + 2 * ov;
        auto plane = [&](float2 out) {
            float2 e0 = m30 + out * (halfSpan + ov) - along * ov, e1 = m12 + out * (halfSpan + ov) + along * ov;
            float3 hint = normalize(float3{out.x, 1.5f, out.y});
            roof.quad(v3(e0, eaveY), v3(e1, eaveY), rB, rA, {0, slope}, {L, slope}, {L, 0}, {0, 0}, hint);
        };
        plane(outA);
        plane(outA * -1.f);
    } else {
        // Flat roof inside the parapet.
        std::vector<uint32_t> tris = triangulate(fp);
        for (size_t i = 0; i + 2 < tris.size(); i += 3) {
            float2 a = fp[tris[i]], b = fp[tris[i + 1]], c = fp[tris[i + 2]];
            roof.tri(v3(a, H), v3(b, H), v3(c, H), a, b, c, {0, 1, 0});
        }
    }

    ModelData md;
    MaterialData wm;
    wm.baseColor = {desc.color.x, desc.color.y, desc.color.z, 1};
    wm.metallic = 0;
    wm.roughness = 0.85f;
    wm.shading = 3;
    wm.doubleSided = true; // the parapet's inner face
    MaterialData rm;
    rm.baseColor = {desc.roofColor.x, desc.roofColor.y, desc.roofColor.z, 1};
    rm.metallic = 0;
    rm.roughness = 0.9f;
    rm.shading = gable ? 5.f : 4.f;
    rm.doubleSided = gable; // eaves seen from below
    md.materials = {wm, rm};
    walls.part.material = 0;
    roof.part.material = 1;
    md.parts.push_back(std::move(walls.part));
    md.parts.push_back(std::move(roof.part));
    md.nodes.push_back({0, float4x4{}});
    md.nodes.push_back({1, float4x4{}});
    return md;
}

} // namespace kairn
