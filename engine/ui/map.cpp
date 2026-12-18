// The "#map" image for game UI documents: a north-up (-z up) top-down map of the terrain with hill shading, water,
// roads and the buildings in loaded cells. Made once on first use (and again when the terrain changes).
#include "ui/map.h"

#include "terrain/terrain.h"
#include "world/world.h"

#include <algorithm>
#include <cmath>

namespace kairn::ui {

namespace {
float3 lerp(float3 a, float3 b, float t) { return a + (b - a) * t; }
} // namespace

bool mapInfo(World& world, int pixels, MapInfo& info) {
    const TerrainData* t = world.terrain.get();
    if (!t || t->n < 2) return false;
    info.x = t->origin.x;
    info.z = t->origin.y;
    info.size = t->desc.size;
    info.pixels = pixels;
    return true;
}

bool renderMap(World& world, int pixels, std::vector<uint8_t>& rgba, MapInfo& info) {
    if (!mapInfo(world, pixels, info)) return false;
    const TerrainData& t = *world.terrain;
    const int n = pixels;
    const float mpp = info.size / n; // meters per pixel
    struct WaterRect {
        float level, x0, z0, x1, z1;
    };
    std::vector<WaterRect> water;
    world.ecs().each([&](const Water& w, const Transform& tr) {
        bool ocean = w.size.x <= 0 || w.size.y <= 0;
        water.push_back({tr.pos.y, ocean ? -1e9f : tr.pos.x - w.size.x * 0.5f, ocean ? -1e9f : tr.pos.z - w.size.y * 0.5f,
                         ocean ? 1e9f : tr.pos.x + w.size.x * 0.5f, ocean ? 1e9f : tr.pos.z + w.size.y * 0.5f});
    });
    float lo = t.minHeight, hi = std::max(t.maxHeight, t.minHeight + 1.f);
    rgba.assign((size_t)n * n * 4, 255);
    const float3 sun = normalize(float3{-0.6f, 0.75f, -0.5f}); // light from the north-west, as maps usually are
    for (int py = 0; py < n; ++py)
        for (int px = 0; px < n; ++px) {
            float x = info.x + (px + 0.5f) * mpp, z = info.z + (py + 0.5f) * mpp;
            float h = t.heightAt(x, z);
            float e = 2 * mpp; // a little wider than a pixel: smooth shading, not noise
            float dx = t.heightAt(x + e, z) - t.heightAt(x - e, z), dz = t.heightAt(x, z + e) - t.heightAt(x, z - e);
            float3 nrm = normalize(float3{-dx, 2 * e, -dz});
            float shade = std::clamp(0.55f + 0.6f * (dot(nrm, sun) - 0.55f), 0.35f, 1.1f);
            float u = (h - lo) / (hi - lo);
            float steep = 1 - nrm.y;
            // Lowland green to upland olive to rock grey, steep ground greyer.
            float3 c = u < 0.5f ? lerp(float3{0.42f, 0.56f, 0.32f}, float3{0.55f, 0.58f, 0.38f}, u * 2)
                                : lerp(float3{0.55f, 0.58f, 0.38f}, float3{0.66f, 0.64f, 0.6f}, (u - 0.5f) * 2);
            c = lerp(c, float3{0.6f, 0.58f, 0.55f}, std::clamp(steep * 4, 0.f, 1.f));
            c = c * shade;
            for (const WaterRect& w : water)
                if (h < w.level && x >= w.x0 && x <= w.x1 && z >= w.z0 && z <= w.z1) {
                    float depth = std::clamp((w.level - h) / 6.f, 0.f, 1.f);
                    c = lerp(float3{0.42f, 0.62f, 0.76f}, float3{0.2f, 0.38f, 0.58f}, depth);
                }
            if (t.roadMaskAt(x, z) > 40) c = float3{0.3f, 0.3f, 0.32f};
            uint8_t* p = &rgba[((size_t)py * n + px) * 4];
            p[0] = (uint8_t)std::clamp(c.x * 255.f, 0.f, 255.f);
            p[1] = (uint8_t)std::clamp(c.y * 255.f, 0.f, 255.f);
            p[2] = (uint8_t)std::clamp(c.z * 255.f, 0.f, 255.f);
        }
    // Buildings: footprints filled (even-odd), drawn over everything.
    world.ecs().each([&](const Building& b, const Transform& tr) {
        std::vector<float2> pts;
        float minX = 1e9f, minZ = 1e9f, maxX = -1e9f, maxZ = -1e9f;
        for (float2 f : b.desc.footprint) {
            float3 w = tr.pos + tr.rot.rotate(float3{f.x * tr.scale.x, 0, f.y * tr.scale.z});
            pts.push_back({w.x, w.z});
            minX = std::min(minX, w.x), maxX = std::max(maxX, w.x), minZ = std::min(minZ, w.z), maxZ = std::max(maxZ, w.z);
        }
        if (pts.size() < 3) return;
        int x0 = std::max(0, (int)((minX - info.x) / mpp)), x1 = std::min(n - 1, (int)((maxX - info.x) / mpp));
        int y0 = std::max(0, (int)((minZ - info.z) / mpp)), y1 = std::min(n - 1, (int)((maxZ - info.z) / mpp));
        for (int py = y0; py <= y1; ++py)
            for (int px = x0; px <= x1; ++px) {
                float x = info.x + (px + 0.5f) * mpp, z = info.z + (py + 0.5f) * mpp;
                bool in = false;
                for (size_t i = 0, j = pts.size() - 1; i < pts.size(); j = i++)
                    if ((pts[i].y > z) != (pts[j].y > z) &&
                        x < (pts[j].x - pts[i].x) * (z - pts[i].y) / (pts[j].y - pts[i].y) + pts[i].x)
                        in = !in;
                if (!in) continue;
                uint8_t* p = &rgba[((size_t)py * n + px) * 4];
                p[0] = 200, p[1] = 190, p[2] = 176;
            }
    });
    return true;
}

} // namespace kairn::ui
