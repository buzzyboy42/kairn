#include "terrain/roads.h"

#include "core/jobs.h"
#include "terrain/terrain.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace kairn {
namespace {

constexpr float kStep = 2.f;          // meters between centre-line samples
constexpr int kChunkSamples = 32;     // samples per mesh chunk (64 m)
constexpr float kMaxGrade = 0.12f;    // steepest road, rise over run
constexpr float kSmoothMeters = 10.f; // height profile smoothing radius
constexpr float kMaxBank = 40.f;      // widest cut/fill slope beside the road, meters
constexpr float kBedDepth = 0.06f;    // terrain sits this far under the road surface
constexpr float kSkirt = 0.25f;       // road edge drops this far (hides the step to the terrain)

float smooth01(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

float2 catmull(float2 p0, float2 p1, float2 p2, float2 p3, float t) {
    float t2 = t * t, t3 = t2 * t;
    return (p1 * 2.f + (p2 - p0) * t + (p0 * 2.f - p1 * 5.f + p2 * 4.f - p3) * t2 + (p1 * 3.f - p0 - p2 * 3.f + p3) * t3) *
           0.5f;
}

struct Line {
    const RoadDesc* desc;
    float halfW;
    std::vector<float2> p; // centre line
    std::vector<float> s;  // distance along, meters
    std::vector<float> h;  // surface height
};

std::vector<float2> sampleSpline(const std::vector<float2>& pts) {
    std::vector<float2> out;
    size_t n = pts.size();
    for (size_t i = 0; i + 1 < n; ++i) {
        float2 p0 = pts[i ? i - 1 : 0], p1 = pts[i], p2 = pts[i + 1], p3 = pts[std::min(i + 2, n - 1)];
        int k = std::max(1, (int)std::ceil(length(p2 - p1) / kStep));
        for (int j = 0; j < k; ++j) out.push_back(catmull(p0, p1, p2, p3, (float)j / k));
    }
    out.push_back(pts.back());
    return out;
}

// Distance from q to segment ab, and the parameter along it.
float segDist(float2 q, float2 a, float2 b, float& t) {
    float2 ab = b - a;
    float len2 = ab.x * ab.x + ab.y * ab.y;
    t = len2 > 0 ? std::clamp(((q.x - a.x) * ab.x + (q.y - a.y) * ab.y) / len2, 0.f, 1.f) : 0.f;
    float2 c = a + ab * t;
    return length(q - c);
}

// Nearest point of a line to q: distance, and the height there.
float nearest(const Line& l, float2 q, float& height) {
    float best = 1e30f;
    for (size_t i = 0; i + 1 < l.p.size(); ++i) {
        float t;
        float d = segDist(q, l.p[i], l.p[i + 1], t);
        if (d < best) {
            best = d;
            height = l.h.empty() ? 0.f : l.h[i] + (l.h[i + 1] - l.h[i]) * t;
        }
    }
    return best;
}

void boxBlur(std::vector<float>& v, int r) {
    size_t n = v.size();
    std::vector<double> pre(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) pre[i + 1] = pre[i] + v[i];
    std::vector<float> out(n);
    for (size_t i = 0; i < n; ++i) {
        size_t a = i >= (size_t)r ? i - r : 0, b = std::min(n, i + r + 1);
        out[i] = (float)((pre[b] - pre[a]) / (double)(b - a));
    }
    v.swap(out);
}

// Road height profile: terrain height smoothed along the road, grade-limited, pinned where it meets earlier roads.
void profile(Line& l, const std::vector<Line>& earlier, const TerrainData* t) {
    size_t n = l.p.size();
    l.h.assign(n, 0.f);
    if (!t) return;
    std::vector<char> pinned(n, 0);
    std::vector<float> pin(n, 0.f);
    for (size_t i = 0; i < n; ++i) {
        l.h[i] = t->heightAt(l.p[i].x, l.p[i].y);
        // Through a flat area (a town) the road stays at its level.
        for (const TerrainFlat& f : t->desc.flats) {
            float2 d = l.p[i] - f.pos;
            if (length(d) < f.radius) {
                pinned[i] = 1;
                pin[i] = l.h[i];
            }
        }
        for (const Line& e : earlier) {
            float hh;
            if (nearest(e, l.p[i], hh) < e.halfW + l.halfW * 0.5f) {
                pinned[i] = 1;
                pin[i] = hh;
            }
        }
    }
    int r = std::max(1, (int)std::lround(kSmoothMeters / kStep));
    auto applyPins = [&] {
        for (size_t i = 0; i < n; ++i)
            if (pinned[i]) l.h[i] = pin[i];
    };
    applyPins();
    for (int it = 0; it < 3; ++it) {
        boxBlur(l.h, r);
        applyPins();
    }
    float g = kMaxGrade * kStep;
    for (size_t i = 1; i < n; ++i)
        if (!pinned[i]) l.h[i] = std::clamp(l.h[i], l.h[i - 1] - g, l.h[i - 1] + g);
    for (size_t i = n - 1; i-- > 0;)
        if (!pinned[i]) l.h[i] = std::clamp(l.h[i], l.h[i + 1] - g, l.h[i + 1] + g);
}

// Carves the road bed into the terrain and paints the shoulder mask. Works chunk by chunk with a dense buffer over
// the chunk's area; each sample is shaped only by its nearest segment, so chunk borders don't double up.
void stamp(const Line& l, TerrainData& t) {
    float sp = t.desc.spacing;
    int n = (int)t.n;
    float reach = l.halfW + 1.f + kMaxBank;
    int margin = (int)std::ceil(reach / kStep) + 1;
    int segs = (int)l.p.size() - 1;
    for (int c0 = 0; c0 < segs; c0 += kChunkSamples) {
        int c1 = std::min(segs, c0 + kChunkSamples);
        int e0 = std::max(0, c0 - margin), e1 = std::min(segs, c1 + margin);
        float2 lo{1e30f, 1e30f}, hi{-1e30f, -1e30f};
        for (int i = c0; i <= c1; ++i) {
            lo = {std::min(lo.x, l.p[i].x), std::min(lo.y, l.p[i].y)};
            hi = {std::max(hi.x, l.p[i].x), std::max(hi.y, l.p[i].y)};
        }
        int x0 = std::max(0, (int)std::floor((lo.x - reach - t.origin.x) / sp));
        int x1 = std::min(n - 1, (int)std::ceil((hi.x + reach - t.origin.x) / sp));
        int z0 = std::max(0, (int)std::floor((lo.y - reach - t.origin.y) / sp));
        int z1 = std::min(n - 1, (int)std::ceil((hi.y + reach - t.origin.y) / sp));
        if (x0 > x1 || z0 > z1) continue;
        jobs::parallelFor((size_t)(z1 - z0 + 1), [&](size_t zi) {
            int z = z0 + (int)zi;
            for (int x = x0; x <= x1; ++x) {
                float2 q{t.origin.x + x * sp, t.origin.y + z * sp};
                float best = 1e30f, hr = 0;
                int bestSeg = -1;
                for (int i = e0; i < e1; ++i) {
                    float tt;
                    float d = segDist(q, l.p[i], l.p[i + 1], tt);
                    if (d < best) {
                        best = d;
                        bestSeg = i;
                        hr = l.h[i] + (l.h[i + 1] - l.h[i]) * tt;
                    }
                }
                if (bestSeg < c0 || bestSeg >= c1 || best > reach) continue;
                size_t idx = (size_t)z * n + x;
                float& h = t.heights[idx];
                float inner = l.halfW + 1.f;
                float bank = std::clamp(std::abs(h - hr) * 2.5f, 3.f, kMaxBank); // about 22 degrees
                float keep = t.roadMask[idx] / 255.f; // an earlier (wider) road's bed stays as it is
                if (best <= inner + bank && keep < 1.f) {
                    float w = (best <= inner ? 1.f : 1.f - smooth01(inner, inner + bank, best)) * (1.f - keep);
                    h += (hr - kBedDepth - h) * w;
                }
                float m = 1.f - smooth01(l.halfW + 0.5f, l.halfW + 3.f, best);
                uint8_t mb = (uint8_t)std::lround(m * 255.f);
                if (mb > t.roadMask[idx]) t.roadMask[idx] = mb;
            }
        }, 8);
    }
}

// Ribbon mesh for samples [a, b]: skirt, surface, skirt. uv.x = meters from the centre, uv.y = meters along,
// tangent.w = junction (markings fade out where another road crosses).
RoadChunk mesh(const Line& l, int a, int b, const std::vector<Line>& all, int index) {
    RoadChunk c;
    c.name = std::format("#road/{}/{}", l.desc->name, index);
    c.origin = {l.p[a].x, l.h[a], l.p[a].y};
    PartData part;
    int n = (int)l.p.size();
    for (int i = a; i <= b; ++i) {
        float3 P{l.p[i].x, l.h[i], l.p[i].y};
        int ip = std::max(0, i - 1), in = std::min(n - 1, i + 1);
        float3 T = normalize(float3{l.p[in].x, l.h[in], l.p[in].y} - float3{l.p[ip].x, l.h[ip], l.p[ip].y});
        float3 R = normalize(cross(T, float3{0, 1, 0}));
        float3 N = normalize(cross(R, T));
        float junction = 0;
        for (const Line& o : all) {
            if (&o == &l) continue;
            float hh;
            float d = nearest(o, l.p[i], hh);
            junction = std::max(junction, 1.f - smooth01(o.halfW + 0.5f, o.halfW + 2.5f, d));
        }
        float offs[4] = {-(l.halfW + 0.2f), -l.halfW, l.halfW, l.halfW + 0.2f};
        for (int k = 0; k < 4; ++k) {
            bool skirt = k == 0 || k == 3;
            float3 v = P + R * offs[k] - float3{0, skirt ? kSkirt : 0.f, 0} - c.origin;
            float3 nn = skirt ? normalize(N + R * (k == 0 ? -1.f : 1.f)) : N;
            Vertex vx{};
            vx.pos[0] = v.x, vx.pos[1] = v.y, vx.pos[2] = v.z;
            vx.normal[0] = nn.x, vx.normal[1] = nn.y, vx.normal[2] = nn.z;
            vx.uv[0] = offs[k];
            vx.uv[1] = l.s[i];
            vx.tangent[0] = T.x, vx.tangent[1] = T.y, vx.tangent[2] = T.z, vx.tangent[3] = junction;
            part.vertices.push_back(vx);
        }
    }
    for (int i = 0; i < b - a; ++i) {
        uint32_t r0 = i * 4, r1 = (i + 1) * 4;
        for (uint32_t k = 0; k < 3; ++k) { // strips: skirtL-L, L-R, R-skirtR
            uint32_t a0 = r0 + k, b0 = r0 + k + 1, a1 = r1 + k, b1 = r1 + k + 1;
            part.indices.insert(part.indices.end(), {a0, b0, a1, b0, b1, a1});
        }
    }
    MaterialData m;
    m.metallic = 0;
    m.roughness = 0.9f;
    m.normalScale = l.halfW;
    m.shading = l.desc->surface == RoadSurface::Asphalt ? 1.f : 2.f;
    c.mesh.materials.push_back(m);
    c.mesh.parts.push_back(std::move(part));
    c.mesh.nodes.push_back({0, float4x4{}});
    return c;
}

} // namespace

std::vector<float2> roadCenterline(const RoadDesc& road) {
    return road.points.size() < 2 ? road.points : sampleSpline(road.points);
}

std::vector<RoadDesc> sortedRoads(std::vector<RoadDesc> roads) {
    std::stable_sort(roads.begin(), roads.end(), [](const RoadDesc& a, const RoadDesc& b) {
        return a.width != b.width ? a.width > b.width : a.name < b.name;
    });
    return roads;
}

RoadBuild buildRoads(const std::vector<RoadDesc>& roads, TerrainData* t) {
    RoadBuild out;
    if (t) t->roadMask.assign((size_t)t->n * t->n, 0);
    std::vector<Line> lines;
    for (const RoadDesc& r : roads) {
        if (r.points.size() < 2) continue;
        Line l{&r, r.width * 0.5f, sampleSpline(r.points), {}, {}};
        l.s.resize(l.p.size());
        for (size_t i = 1; i < l.p.size(); ++i) l.s[i] = l.s[i - 1] + length(l.p[i] - l.p[i - 1]);
        out.lengthKm += l.s.back() / 1000.f;
        lines.push_back(std::move(l));
    }
    // Heights in priority order: each road conforms to the ones before it, then is carved in.
    for (size_t i = 0; i < lines.size(); ++i) {
        std::vector<Line> earlier(lines.begin(), lines.begin() + i);
        profile(lines[i], earlier, t);
        if (t) stamp(lines[i], *t);
    }
    for (const Line& l : lines) {
        int segs = (int)l.p.size() - 1, k = 0;
        for (int a = 0; a < segs; a += kChunkSamples) out.chunks.push_back(mesh(l, a, std::min(segs, a + kChunkSamples), lines, k++));
    }
    return out;
}

} // namespace kairn
