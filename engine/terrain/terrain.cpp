#include "terrain/terrain.h"
#include "terrain/roads.h"

#include "core/cook.h"
#include "core/jobs.h"

#include <stb_image.h>

#include <bit>
#include <cstring>
#include <format>

namespace fs = std::filesystem;

namespace kairn {

// --- Noise -----------------------------------------------------------------------------------------

namespace {

inline uint32_t hash2(int x, int y, uint32_t seed) {
    uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

// Gradient noise in [-1, 1] with a quintic fade (Perlin 2002 style, hashed gradients).
float gradNoise(float x, float y, uint32_t seed) {
    int xi = (int)std::floor(x), yi = (int)std::floor(y);
    float fx = x - xi, fy = y - yi;
    auto grad = [&](int ix, int iy, float dx, float dy) {
        float a = (hash2(ix, iy, seed) & 0xffff) * (6.2831853f / 65536.f);
        return std::cos(a) * dx + std::sin(a) * dy;
    };
    float u = fx * fx * fx * (fx * (fx * 6 - 15) + 10), v = fy * fy * fy * (fy * (fy * 6 - 15) + 10);
    float n00 = grad(xi, yi, fx, fy), n10 = grad(xi + 1, yi, fx - 1, fy);
    float n01 = grad(xi, yi + 1, fx, fy - 1), n11 = grad(xi + 1, yi + 1, fx - 1, fy - 1);
    float nx0 = n00 + (n10 - n00) * u, nx1 = n01 + (n11 - n01) * u;
    return (nx0 + (nx1 - nx0) * v) * 1.41421356f;
}

float fbm(float x, float y, uint32_t seed, int octaves) {
    float sum = 0, amp = 0.5f, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * gradNoise(x, y, seed + o * 1013);
        norm += amp;
        // rotate between octaves to hide the grid
        float nx = 1.6f * x - 1.2f * y, ny = 1.2f * x + 1.6f * y;
        x = nx + 17.3f;
        y = ny - 9.1f;
        amp *= 0.5f;
    }
    return sum / norm;
}

// Ridged multifractal (Musgrave): sharp crests, smooth valleys. Returns about 0..1.
float ridged(float x, float y, uint32_t seed, int octaves) {
    float sum = 0, amp = 0.5f, weight = 1, norm = 0;
    for (int o = 0; o < octaves; ++o) {
        float n = 1.f - std::fabs(gradNoise(x, y, seed + 7919 + o * 613));
        n *= n * weight;
        weight = std::clamp(n * 2.f, 0.f, 1.f);
        sum += n * amp;
        norm += amp;
        float nx = 1.6f * x - 1.2f * y, ny = 1.2f * x + 1.6f * y;
        x = nx - 31.7f;
        y = ny + 4.3f;
        amp *= 0.5f;
    }
    return sum / norm;
}

float smoothstep(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

} // namespace

float terrainNoise(float x, float z, uint32_t seed) { return fbm(x, z, seed, 4); }

// --- TerrainData ---------------------------------------------------------------------------------------

float TerrainData::sample(int x, int z) const {
    x = std::clamp(x, 0, (int)n - 1);
    z = std::clamp(z, 0, (int)n - 1);
    return heights[(size_t)z * n + x];
}

float TerrainData::heightAt(float x, float z) const {
    float sx = (x - origin.x) / desc.spacing, sz = (z - origin.y) / desc.spacing;
    sx = std::clamp(sx, 0.f, (float)(n - 1));
    sz = std::clamp(sz, 0.f, (float)(n - 1));
    int ix = std::min((int)sx, (int)n - 2), iz = std::min((int)sz, (int)n - 2);
    float fx = sx - ix, fz = sz - iz;
    float h00 = sample(ix, iz), h10 = sample(ix + 1, iz), h01 = sample(ix, iz + 1), h11 = sample(ix + 1, iz + 1);
    return (h00 * (1 - fx) + h10 * fx) * (1 - fz) + (h01 * (1 - fx) + h11 * fx) * fz;
}

float3 TerrainData::normalAt(float x, float z) const {
    float e = desc.spacing;
    float dx = heightAt(x + e, z) - heightAt(x - e, z);
    float dz = heightAt(x, z + e) - heightAt(x, z - e);
    return normalize(float3{-dx, 2 * e, -dz});
}

bool TerrainData::contains(float x, float z) const {
    float s = desc.spacing * (n - 1);
    return x >= origin.x && z >= origin.y && x <= origin.x + s && z <= origin.y + s;
}

float2 TerrainData::nodeRange(uint32_t level, uint32_t nx, uint32_t nz) const {
    uint32_t per = (desc.cells() / kLeafCells) >> level;
    return nodeMinMax[level][(size_t)nz * per + nx];
}

std::string validateTerrain(const TerrainDesc& d) {
    if (!(d.spacing >= 0.25f && d.spacing <= 64)) return "terrain.spacing must be 0.25-64 meters";
    float cellsF = d.size / d.spacing;
    uint32_t cells = d.cells();
    if (std::fabs(cellsF - cells) > 1e-3f || !std::has_single_bit(cells) || cells < 64 || cells > 4096)
        return std::format("terrain.size / spacing must be a power of two from 64 to 4096 (got {} / {} = {:.6g}); "
                           "e.g. size 2048 with spacing 1, or size 4096 with spacing 2",
                           d.size, d.spacing, cellsF);
    if (!(d.height >= 0)) return "terrain.height must be >= 0";
    if (!(d.featureSize > 0)) return "terrain.feature_size must be > 0";
    if (d.mountains < 0 || d.mountains > 1) return "terrain.mountains must be 0-1";
    for (const TerrainFlat& f : d.flats)
        if (!(f.radius >= 0) || !(f.falloff >= 0)) return "terrain.flat: radius and falloff must be >= 0";
    return "";
}

uint8_t TerrainData::roadMaskAt(float x, float z) const {
    if (roadMask.empty()) return 0;
    int ix = std::clamp((int)std::lround((x - origin.x) / desc.spacing), 0, (int)n - 1);
    int iz = std::clamp((int)std::lround((z - origin.y) / desc.spacing), 0, (int)n - 1);
    return roadMask[(size_t)iz * n + ix];
}

std::shared_ptr<TerrainData> buildTerrain(const TerrainDesc& d, const fs::path& projectDir, std::string& err,
                                          const std::vector<RoadDesc>* roads, RoadBuild* roadsOut) {
    err = validateTerrain(d);
    if (!err.empty()) return nullptr;
    auto t = std::make_shared<TerrainData>();
    t->desc = d;
    uint32_t cells = d.cells();
    uint32_t n = t->n = cells + 1;
    t->origin = d.center - float2{d.size * 0.5f, d.size * 0.5f};
    t->heights.resize((size_t)n * n);

    if (!d.heightmap.empty()) {
        fs::path p = projectDir / d.heightmap;
        int w = 0, h = 0, ch = 0;
        stbi_us* img = stbi_load_16(p.string().c_str(), &w, &h, &ch, 1);
        if (!img) {
            err = "terrain.heightmap '" + d.heightmap + "': " + (stbi_failure_reason() ? stbi_failure_reason() : "cannot load");
            return nullptr;
        }
        // Resample (bilinear) to the sample grid; image row 0 is the north edge (-Z).
        jobs::parallelFor(n, [&](size_t z) {
            for (uint32_t x = 0; x < n; ++x) {
                float u = (float)x / cells * (w - 1), v = (float)z / cells * (h - 1);
                int x0 = std::min((int)u, w - 2 < 0 ? 0 : w - 2), y0 = std::min((int)v, h - 2 < 0 ? 0 : h - 2);
                int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
                float fx = u - x0, fy = v - y0;
                auto px = [&](int a, int b) { return img[(size_t)b * w + a] / 65535.f; };
                float val = (px(x0, y0) * (1 - fx) + px(x1, y0) * fx) * (1 - fy) + (px(x0, y1) * (1 - fx) + px(x1, y1) * fx) * fy;
                t->heights[z * n + x] = d.base + val * d.height;
            }
        }, 8);
        stbi_image_free(img);
    } else {
        // Noise heights are cooked (docs/shipping.md): the same settings always give the same heights, so they are
        // kept under a hash of those settings. Bump kNoiseVersion when the generator below changes.
        constexpr uint32_t kNoiseVersion = 1;
        float key[] = {(float)kNoiseVersion, d.size, d.spacing, d.center.x, d.center.y, d.base, d.height,
                       (float)d.seed, d.featureSize, d.mountains};
        fs::path cached = cook::dir() / "terrain" / ("heights_" + cook::hex(cook::hash(key, sizeof key)) + ".bin");
        std::vector<uint8_t> bytes;
        if (cook::enabled() && cook::readFile(cached, bytes) && bytes.size() == t->heights.size() * sizeof(float)) {
            std::memcpy(t->heights.data(), bytes.data(), bytes.size());
            t->fromCook = true;
        }
        // Hills (fbm) everywhere, ridged mountains where a low-frequency mask says so, valleys flattened by a curve.
        uint32_t seed = d.seed * 2654435761u;
        if (!t->fromCook) {
        jobs::parallelFor(n, [&](size_t z) {
            for (uint32_t x = 0; x < n; ++x) {
                float wx = (t->origin.x + x * d.spacing) / d.featureSize, wz = (t->origin.y + z * d.spacing) / d.featureSize;
                // domain warp for less regular shapes
                float qx = wx + 0.35f * fbm(wx + 3.1f, wz - 1.7f, seed + 11, 3);
                float qz = wz + 0.35f * fbm(wx - 5.2f, wz + 2.3f, seed + 23, 3);
                float hills = fbm(qx, qz, seed, 7) * 0.5f + 0.5f;
                float mask = smoothstep(0.35f, 0.75f, fbm(wx * 0.35f + 9.f, wz * 0.35f - 4.f, seed + 37, 3) * 0.5f + 0.5f);
                float mount = ridged(qx * 1.3f, qz * 1.3f, seed, 7);
                float m = d.mountains * mask;
                float v = hills * (1 - m) + (0.35f * hills + mount) * m;
                v = std::clamp(v, 0.f, 1.f);
                v = v * v * (1.6f - 0.6f * v); // broaden valleys and plains
                t->heights[z * n + x] = d.base + v * d.height;
            }
        }, 8);
        // Normalize to use the full relief range.
        float lo = 1e30f, hi = -1e30f;
        for (float h : t->heights) lo = std::min(lo, h), hi = std::max(hi, h);
        if (hi > lo)
            for (float& h : t->heights) h = d.base + (h - lo) / (hi - lo) * d.height;
        if (cook::enabled()) cook::writeFile(cached, t->heights.data(), t->heights.size() * sizeof(float));
        }
    }

    // Flattened areas, in order (later ones win where they overlap).
    for (const TerrainFlat& f : d.flats) {
        float target = f.hasHeight ? f.height : t->heightAt(f.pos.x, f.pos.y);
        float reach = f.radius + f.falloff;
        int x0 = std::max(0, (int)std::floor((f.pos.x - reach - t->origin.x) / d.spacing));
        int x1 = std::min((int)n - 1, (int)std::ceil((f.pos.x + reach - t->origin.x) / d.spacing));
        int z0 = std::max(0, (int)std::floor((f.pos.y - reach - t->origin.y) / d.spacing));
        int z1 = std::min((int)n - 1, (int)std::ceil((f.pos.y + reach - t->origin.y) / d.spacing));
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) {
                float dx = t->origin.x + x * d.spacing - f.pos.x, dz = t->origin.y + z * d.spacing - f.pos.y;
                float dist = std::sqrt(dx * dx + dz * dz);
                float w = f.falloff > 0 ? 1.f - smoothstep(f.radius, reach, dist) : (dist <= f.radius ? 1.f : 0.f);
                float& h = t->heights[(size_t)z * n + x];
                h += (target - h) * w;
            }
    }

    if (roads && !roads->empty()) {
        RoadBuild rb = buildRoads(*roads, t.get());
        if (roadsOut) *roadsOut = std::move(rb);
    }

    t->minHeight = 1e30f;
    t->maxHeight = -1e30f;
    for (float h : t->heights) t->minHeight = std::min(t->minHeight, h), t->maxHeight = std::max(t->maxHeight, h);

    // Quadtree min/max.
    uint32_t leaves = cells / TerrainData::kLeafCells;
    t->levels = (uint32_t)std::countr_zero(leaves) + 1;
    t->nodeMinMax.resize(t->levels);
    t->nodeMinMax[0].resize((size_t)leaves * leaves);
    jobs::parallelFor(leaves, [&](size_t nz) {
        for (uint32_t nx = 0; nx < leaves; ++nx) {
            float lo = 1e30f, hi = -1e30f;
            for (uint32_t z = 0; z <= TerrainData::kLeafCells; ++z)
                for (uint32_t x = 0; x <= TerrainData::kLeafCells; ++x) {
                    float h = t->heights[(nz * TerrainData::kLeafCells + z) * n + nx * TerrainData::kLeafCells + x];
                    lo = std::min(lo, h), hi = std::max(hi, h);
                }
            t->nodeMinMax[0][nz * leaves + nx] = {lo, hi};
        }
    }, 4);
    for (uint32_t l = 1; l < t->levels; ++l) {
        uint32_t per = leaves >> l, child = per * 2;
        t->nodeMinMax[l].resize((size_t)per * per);
        for (uint32_t z = 0; z < per; ++z)
            for (uint32_t x = 0; x < per; ++x) {
                float2 r{1e30f, -1e30f};
                for (uint32_t k = 0; k < 4; ++k) {
                    float2 c = t->nodeMinMax[l - 1][(size_t)(z * 2 + (k >> 1)) * child + x * 2 + (k & 1)];
                    r.x = std::min(r.x, c.x), r.y = std::max(r.y, c.y);
                }
                t->nodeMinMax[l][(size_t)z * per + x] = r;
            }
    }
    static uint64_t revisions = 0;
    t->revision = ++revisions;
    return t;
}

} // namespace kairn
