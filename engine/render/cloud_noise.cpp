// Tileable 3D noise for volumetric clouds and fog (Schneider 2015, "The Real-Time Volumetric Cloudscapes of Horizon
// Zero Dawn"), generated once on the CPU at startup:
//   shape  64^3 RGBA8: R Perlin-Worley (billowy base shape), G/B/A Worley at 4, 8, 16 cells (erosion fbm)
//   detail 32^3 RGBA8: Worley at 4, 8, 16 cells (edge detail; also fog wisps)
#include "render/cloud_noise.h"

#include "core/jobs.h"

#include <algorithm>
#include <cmath>

namespace kairn {

namespace {

uint32_t hash3(int x, int y, int z, uint32_t seed) {
    uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ (uint32_t)z * 83492791u ^ seed * 2654435761u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

float unit(uint32_t h) { return (float)(h & 0xffffff) / 16777216.f; }

// Worley (cellular) noise with `cells` feature points per axis, wrapping at the edges: 1 at a feature point.
float worley(float x, float y, float z, int cells, uint32_t seed) {
    float px = x * cells, py = y * cells, pz = z * cells;
    int cx = (int)std::floor(px), cy = (int)std::floor(py), cz = (int)std::floor(pz);
    float best = 1e9f;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                int gx = cx + dx, gy = cy + dy, gz = cz + dz;
                int wx = (gx % cells + cells) % cells, wy = (gy % cells + cells) % cells, wz = (gz % cells + cells) % cells;
                uint32_t h = hash3(wx, wy, wz, seed);
                float fx = gx + unit(h), fy = gy + unit(h * 747796405u + 1), fz = gz + unit(h * 2891336453u + 7);
                float d = (fx - px) * (fx - px) + (fy - py) * (fy - py) + (fz - pz) * (fz - pz);
                best = std::min(best, d);
            }
    return std::clamp(1.f - std::sqrt(best), 0.f, 1.f);
}

// Periodic gradient noise, about -1..1.
float perlin(float x, float y, float z, int period, uint32_t seed) {
    float px = x * period, py = y * period, pz = z * period;
    int ix = (int)std::floor(px), iy = (int)std::floor(py), iz = (int)std::floor(pz);
    float fx = px - ix, fy = py - iy, fz = pz - iz;
    auto grad = [&](int gx, int gy, int gz, float dx, float dy, float dz) {
        uint32_t h = hash3((gx % period + period) % period, (gy % period + period) % period, (gz % period + period) % period, seed);
        static const float g[12][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1},
                                       {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}};
        const float* v = g[h % 12];
        return v[0] * dx + v[1] * dy + v[2] * dz;
    };
    auto fade = [](float t) { return t * t * t * (t * (t * 6 - 15) + 10); };
    float u = fade(fx), v = fade(fy), w = fade(fz);
    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    float r = 0;
    float c[2][2][2];
    for (int k = 0; k < 2; ++k)
        for (int j = 0; j < 2; ++j)
            for (int i = 0; i < 2; ++i) c[k][j][i] = grad(ix + i, iy + j, iz + k, fx - i, fy - j, fz - k);
    r = lerp(lerp(lerp(c[0][0][0], c[0][0][1], u), lerp(c[0][1][0], c[0][1][1], u), v),
             lerp(lerp(c[1][0][0], c[1][0][1], u), lerp(c[1][1][0], c[1][1][1], u), v), w);
    return r;
}

// Quantizes channel c of `src` (4 floats per texel) into `dst`, stretched so the 1st-99th percentiles span 0-1
// (raw Worley and Perlin-Worley values bunch up in a narrow band).
void stretch(const std::vector<float>& src, std::vector<uint8_t>& dst, int c) {
    std::vector<float> v;
    v.reserve(src.size() / 4);
    for (size_t i = c; i < src.size(); i += 4) v.push_back(src[i]);
    std::vector<float> sorted = v;
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 100, sorted.end());
    float lo = sorted[sorted.size() / 100];
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() * 99 / 100, sorted.end());
    float hi = sorted[sorted.size() * 99 / 100];
    for (size_t i = 0; i < v.size(); ++i)
        dst[i * 4 + c] = (uint8_t)std::lround(std::clamp((v[i] - lo) / std::max(hi - lo, 1e-6f), 0.f, 1.f) * 255.f);
}

} // namespace

CloudNoise generateCloudNoise() {
    CloudNoise n;
    const int S = CloudNoise::kShape, D = CloudNoise::kDetail;
    n.shape.resize((size_t)S * S * S * 4);
    n.detail.resize((size_t)D * D * D * 4);
    std::vector<float> shape((size_t)S * S * S * 4), detail((size_t)D * D * D * 4);
    jobs::parallelFor((size_t)S, [&](size_t z) {
        for (int y = 0; y < S; ++y)
            for (int x = 0; x < S; ++x) {
                float fx = (x + 0.5f) / S, fy = (y + 0.5f) / S, fz = (z + 0.5f) / S;
                float p = 0, amp = 1, norm = 0;
                for (int o = 0; o < 4; ++o) {
                    p += perlin(fx, fy, fz, 4 << o, 11 + o) * amp;
                    norm += amp;
                    amp *= 0.5f;
                }
                p = std::clamp(p / norm * 0.5f + 0.5f, 0.f, 1.f);
                float w4 = worley(fx, fy, fz, 4, 1), w8 = worley(fx, fy, fz, 8, 2), w16 = worley(fx, fy, fz, 16, 3);
                float wfbm = w4 * 0.625f + w8 * 0.25f + w16 * 0.125f;
                // Perlin-Worley: Perlin remapped by the Worley fbm (billowy, with connected bulk).
                float pw = std::clamp((p - (wfbm - 1.f)) / (1.f - (wfbm - 1.f)), 0.f, 1.f);
                float* t = &shape[(((size_t)z * S + y) * S + x) * 4];
                t[0] = pw;
                t[1] = w4;
                t[2] = w8;
                t[3] = w16;
            }
    }, 1);
    jobs::parallelFor((size_t)D, [&](size_t z) {
        for (int y = 0; y < D; ++y)
            for (int x = 0; x < D; ++x) {
                float fx = (x + 0.5f) / D, fy = (y + 0.5f) / D, fz = (z + 0.5f) / D;
                float* t = &detail[(((size_t)z * D + y) * D + x) * 4];
                t[0] = worley(fx, fy, fz, 4, 21);
                t[1] = worley(fx, fy, fz, 8, 22);
                t[2] = worley(fx, fy, fz, 16, 23);
                t[3] = 1.f;
            }
    }, 1);
    for (int c = 0; c < 4; ++c) stretch(shape, n.shape, c);
    for (int c = 0; c < 4; ++c) stretch(detail, n.detail, c);
    return n;
}

} // namespace kairn
