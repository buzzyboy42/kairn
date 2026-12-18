// Probe global illumination: the scene the probe rays see, probe scheduling, and the GPU passes.
// Overview in render/gi.h and docs/lighting.md; shaders in shaders/gi*.slang.
#include "assets/assets.h"
#include "core/log.h"
#include "render/renderer.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <random>
#include <unordered_set>

namespace kairn {

using rhi::Format;
using rhi::TextureHandle;

namespace {

constexpr float kGiScale = 1.f / 32.f; // stored = physical * scale (keeps sunlit bounce under the fp16 limit)

uint32_t packRgba8(float3 c) {
    auto q = [](float v) { return (uint32_t)std::lround(std::clamp(v, 0.f, 1.f) * 255.f); };
    return q(c.x) | q(c.y) << 8 | q(c.z) << 16 | 255u << 24;
}

uint32_t packOct(float3 n) {
    float l1 = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
    if (l1 < 1e-20f) return 0x7fff0000u; // straight up
    float px = n.x / l1, pz = n.z / l1;
    if (n.y < 0) {
        float ox = (1 - std::abs(pz)) * (px >= 0 ? 1.f : -1.f);
        float oz = (1 - std::abs(px)) * (pz >= 0 ? 1.f : -1.f);
        px = ox, pz = oz;
    }
    auto q = [](float v) { return (uint32_t)(uint16_t)(int16_t)std::lround(std::clamp(v, -1.f, 1.f) * 32767.f); };
    return q(px) | q(pz) << 16;
}

// The diffuse color light bounces off, from a material (textures by their mean color, procedural looks by theirs).
float3 bounceAlbedo(const GpuMaterial& m) {
    const MaterialData& p = m.params;
    float3 c = float3{p.baseColor.x, p.baseColor.y, p.baseColor.z} * m.averageColor;
    switch ((int)std::lround(p.shading)) {
    case 1: c = {0.06f, 0.06f, 0.062f}; break; // asphalt
    case 2: c = {0.16f, 0.12f, 0.085f}; break; // dirt road
    case 3: c = c * 0.75f; break;              // facade: dark windows
    case 4: c = c * 0.9f; break;
    case 5: c = c * 0.85f; break;
    default: break;
    }
    return c * (1.f - 0.85f * std::clamp(p.metallic, 0.f, 1.f));
}

int floorDiv(float v, float s) { return (int)std::floor(v / s); }

float4 row(const float4x4& m, int r) { return {m.m[0][r], m.m[1][r], m.m[2][r], m.m[3][r]}; }

} // namespace

std::string Renderer::giStatus() const {
    const GiState& g = gi_;
    if (!g.active) return "gi " + g.status;
    return std::format("gi {} | {} cascades of {}x{}x{} probes ({:g} m, {:g} m{}) | {} probes/frame, {} instances{} | "
                       "{} meshes ({}k tris)",
                       g.status, g.cascades, g.dims.x, g.dims.y, g.dims.z, g.spacing[0], g.spacing[1],
                       g.cascades > 2 ? std::format(", {:g} m", g.spacing[2]) : "", g.lastProbes, g.lastInstances,
                       g.hardware ? (g.lastSkinned ? std::format(", {} posed", g.lastSkinned) : std::string())
                                  : std::format(", {} boxes", g.lastBoxes),
                       g.models.size(),
                       g.blasTriangles / 1000);
}

void Renderer::giDestroy() {
    GiState& g = gi_;
    for (auto t : {g.irradiance, g.distance, g.trace})
        if (t) device_->destroyTexture(t);
    for (auto& [m, e] : g.models)
        if (e.blas) device_->destroyAccel(e.blas);
    for (auto& [id, se] : g.skinned)
        if (se.blas) device_->destroyAccel(se.blas);
    g.skinned.clear();
    if (g.terrainBlas) device_->destroyAccel(g.terrainBlas);
    if (g.tlas) device_->destroyAccel(g.tlas);
    if (g.triangles) device_->destroyBuffer(g.triangles);
    g = GiState{};
}

void Renderer::giBind(rhi::CommandList* cmd) {
    cmd->setData(5, &giConstants_, sizeof giConstants_);
    bool on = gi_.active && gi_.irradiance;
    cmd->setTexture(14, on ? gi_.irradiance : assets_->white());
    cmd->setTexture(15, on ? gi_.distance : assets_->white());
}

void Renderer::giBindTrace(rhi::CommandList* cmd, const FramePlan& plan, uint32_t buf, uint32_t tex) {
    GiState& g = gi_;
    cmd->setData(buf, &giConstants_, sizeof giConstants_);
    cmd->setTexture(tex, g.irradiance);
    cmd->setTexture(tex + 1, g.distance);
    cmd->setData(buf + 2, g.instanceData.data(), g.instanceData.size() * sizeof(GiInstanceGpu));
    cmd->setBuffer(buf + 3, g.triangles);
    TerrainConstants tc = plan.terrainConstants;
    if (!plan.terrain) tc.grid = {0, 0, 1, 0};
    cmd->setData(buf + 4, &tc, sizeof tc);
    cmd->setTexture(tex + 2, plan.terrain && terrainHeight_ ? terrainHeight_ : assets_->white());
    cmd->setTexture(tex + 3, plan.terrain && terrainNormal_ ? terrainNormal_ : assets_->white());
    cmd->setTexture(tex + 4, cloudShadowTexture());
    cmd->setAccel(buf + 6, g.tlas);
}

// An animated character's own bottom level, refit to this frame's pose (CPU skinning of the model's ray tracing
// geometry, the coarsest LOD). Null if the model has no skinned ray tracing geometry.
// Appends the posed vertices to gi_.skinScratch and a refit (positions point into it: fixed up after the loop).
rhi::AccelHandle Renderer::skinnedBlas(const FramePlan& plan, const GiCandidate& c, bool refit,
                                       std::vector<rhi::BlasRefit>& refits) {
    GiState& g = gi_;
    const Model* m = c.model;
    if (!m->skin || !m->proxyGeometry) return {};
    const std::vector<PartData>& parts = *m->proxyGeometry;
    size_t nverts = 0;
    for (const PartData& p : parts) {
        if (p.skin.size() != p.vertices.size()) return {};
        nverts += p.vertices.size();
    }
    if (!nverts || c.joints + m->skin->joints.size() > plan.joints.size()) return {};
    GiState::SkinnedEntry& se = g.skinned[c.entity];
    if (se.model != m || se.serial != m->serial) {
        if (se.blas) device_->destroyAccel(se.blas);
        se = {m, m->serial, 0, {}};
        std::vector<float3> pos;
        std::vector<uint32_t> idx;
        for (const PartData& p : parts) { // the same triangles, in the same order, as giScene's
            uint32_t base = (uint32_t)pos.size();
            for (const Vertex& v : p.vertices) pos.push_back({v.pos[0], v.pos[1], v.pos[2]});
            for (size_t i = 0; i + 2 < p.indices.size(); i += 3)
                idx.insert(idx.end(), {base + p.indices[i], base + p.indices[i + 1], base + p.indices[i + 2]});
        }
        rhi::BufferHandle vb = device_->createBuffer({pos.size() * sizeof(float3), pos.data(), "gi skinned vertices"});
        rhi::BufferHandle ib = device_->createBuffer({idx.size() * 4, idx.data(), "gi skinned indices"});
        rhi::BlasDesc d{vb, (uint32_t)sizeof(float3), (uint32_t)pos.size(), ib, (uint32_t)idx.size(), "skinned"};
        d.refittable = true;
        se.blas = device_->createBlas(d);
        device_->destroyBuffer(vb);
        device_->destroyBuffer(ib);
    }
    se.lastFrame = g.frame;
    if (!se.blas || !refit) return se.blas; // not this frame: last frame's pose
    const float4x4* J = plan.joints.data() + c.joints;
    std::vector<float3>& out = g.skinScratch;
    size_t k = out.size();
    out.resize(k + nverts);
    refits.push_back({se.blas, (const float*)(uintptr_t)k, (uint32_t)nverts}); // offset for now
    for (const PartData& p : parts)
        for (size_t i = 0; i < p.vertices.size(); ++i, ++k) {
            const Vertex& v = p.vertices[i];
            const SkinVertex& s = p.skin[i];
            float3 rest{v.pos[0], v.pos[1], v.pos[2]};
            uint32_t wsum = s.weights[0] + s.weights[1] + s.weights[2] + s.weights[3];
            if (!wsum) { // rigid part of a skinned model
                out[k] = rest;
                continue;
            }
            float3 acc{0, 0, 0};
            for (int j = 0; j < 4; ++j)
                if (s.weights[j]) acc = acc + J[s.joints[j]].transformPoint(rest) * (s.weights[j] / 255.f);
            out[k] = acc;
        }
    return se.blas;
}

// Bottom levels and triangle records for the models near the camera; the terrain's bottom level.
void Renderer::giScene(const FramePlan& plan, bool hardware) {
    GiState& g = gi_;
    // Drop models that were unloaded or reloaded.
    if (assets_->generation() != g.assetsGeneration) {
        g.assetsGeneration = assets_->generation();
        std::unordered_set<uint64_t> live;
        for (const Model* m : assets_->models()) live.insert(m->serial);
        for (int k = 0; k < 3; ++k)
            if (const Model* p = assets_->primitive((PrimitiveKind)k)) live.insert(p->serial);
        for (auto it = g.models.begin(); it != g.models.end();) {
            if (!live.count(it->second.serial)) {
                if (it->second.blas) device_->destroyAccel(it->second.blas);
                g.deadTriangles += it->second.triCount;
                g.blasTriangles -= it->second.triCount;
                it = g.models.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const GiCandidate& c : plan.giCands) {
        const Model* m = c.model;
        auto found = g.models.find(m);
        if (found != g.models.end()) {
            if (found->second.serial == m->serial) continue;
            if (found->second.blas) device_->destroyAccel(found->second.blas);
            g.deadTriangles += found->second.triCount;
            g.blasTriangles -= found->second.triCount;
            g.models.erase(found);
        }
        GiState::ModelEntry e;
        e.serial = m->serial;
        e.boundsMin = m->boundsMin;
        e.boundsMax = m->boundsMax;
        e.triBase = (uint32_t)(g.triCpu.size() / 2);
        std::vector<float3> pos;
        std::vector<uint32_t> idx;
        float3 albedoSum{0, 0, 0};
        float areaSum = 0;
        if (m->proxyGeometry)
            for (const PartData& part : *m->proxyGeometry) {
                const GpuMaterial& mat = m->materials[std::min<size_t>(part.material, m->materials.size() - 1)];
                float3 albedo = bounceAlbedo(mat);
                uint32_t packed = packRgba8(albedo);
                if (mat.params.doubleSided || mat.params.alphaCutoff > 0) e.twoSided = true;
                uint32_t base = (uint32_t)pos.size();
                for (const Vertex& v : part.vertices) pos.push_back({v.pos[0], v.pos[1], v.pos[2]});
                for (size_t i = 0; i + 2 < part.indices.size(); i += 3) {
                    uint32_t a = part.indices[i], b = part.indices[i + 1], cc = part.indices[i + 2];
                    float3 pa = pos[base + a], pb = pos[base + b], pc = pos[base + cc];
                    float3 n = cross(pb - pa, pc - pa);
                    float area = length(n);
                    idx.insert(idx.end(), {base + a, base + b, base + cc});
                    g.triCpu.push_back(packOct(area > 1e-12f ? n * (1.f / area) : float3{0, 1, 0}));
                    g.triCpu.push_back(packed);
                    albedoSum = albedoSum + albedo * area;
                    areaSum += area;
                }
            }
        e.triCount = (uint32_t)(idx.size() / 3);
        e.albedo = packRgba8(areaSum > 0 ? albedoSum * (1.f / areaSum) : float3{0.5f, 0.5f, 0.5f});
        if (e.triCount == 0) {
            g.models[m] = e; // nothing to trace (no CPU geometry kept, e.g. HLOD proxies); remembered so we don't retry
            continue;
        }
        g.trianglesDirty = true;
        g.blasTriangles += e.triCount;
        if (hardware) {
            rhi::BufferHandle vb = device_->createBuffer({pos.size() * sizeof(float3), pos.data(), "gi blas vertices"});
            rhi::BufferHandle ib = device_->createBuffer({idx.size() * 4, idx.data(), "gi blas indices"});
            e.blas = device_->createBlas({vb, (uint32_t)sizeof(float3), (uint32_t)pos.size(), ib, (uint32_t)idx.size(),
                                          m->path.c_str()});
            device_->destroyBuffer(vb);
            device_->destroyBuffer(ib);
        }
        g.models[m] = e;
    }

    // Terrain: one bottom level from a decimated grid (rays don't need every sample).
    if (hardware && plan.terrain && (plan.terrain->revision != g.terrainRevision || !g.terrainBlas)) {
        const TerrainData& td = *plan.terrain;
        g.terrainRevision = td.revision;
        if (g.terrainBlas) device_->destroyAccel(g.terrainBlas);
        uint32_t cells = td.n - 1;
        uint32_t step = std::max<uint32_t>(1, (cells + 511) / 512);
        uint32_t q = (cells + step - 1) / step; // quads per side
        std::vector<float3> pos;
        pos.reserve((size_t)(q + 1) * (q + 1));
        for (uint32_t z = 0; z <= q; ++z)
            for (uint32_t x = 0; x <= q; ++x) {
                uint32_t sx = std::min(x * step, cells), sz = std::min(z * step, cells);
                pos.push_back({td.origin.x + sx * td.desc.spacing, td.sample((int)sx, (int)sz),
                               td.origin.y + sz * td.desc.spacing});
            }
        std::vector<uint32_t> idx;
        idx.reserve((size_t)q * q * 6);
        for (uint32_t z = 0; z < q; ++z)
            for (uint32_t x = 0; x < q; ++x) {
                uint32_t i0 = z * (q + 1) + x, i1 = i0 + 1, i2 = i0 + (q + 1), i3 = i2 + 1;
                idx.insert(idx.end(), {i0, i2, i1, i1, i2, i3}); // counter-clockwise seen from above
            }
        rhi::BufferHandle vb = device_->createBuffer({pos.size() * sizeof(float3), pos.data(), "gi terrain vertices"});
        rhi::BufferHandle ib = device_->createBuffer({idx.size() * 4, idx.data(), "gi terrain indices"});
        g.terrainBlas = device_->createBlas({vb, (uint32_t)sizeof(float3), (uint32_t)pos.size(), ib, (uint32_t)idx.size(), "terrain"});
        device_->destroyBuffer(vb);
        device_->destroyBuffer(ib);
        g.terrainTriCount = (uint32_t)(idx.size() / 3);
        log::info("gi", "terrain ray tracing mesh: {}x{} quads ({} m)", q, q, step * td.desc.spacing);
    }

    // Compact the triangle records once half of them belong to unloaded models.
    if (g.deadTriangles > 0 && g.deadTriangles * 2 > g.triCpu.size() / 2) {
        std::vector<uint32_t> fresh;
        fresh.reserve(g.triCpu.size() - g.deadTriangles * 2);
        for (auto& [m, e] : g.models) {
            uint32_t base = (uint32_t)(fresh.size() / 2);
            fresh.insert(fresh.end(), g.triCpu.begin() + e.triBase * 2, g.triCpu.begin() + (e.triBase + e.triCount) * 2);
            e.triBase = base;
        }
        g.triCpu.swap(fresh);
        g.deadTriangles = 0;
        g.trianglesDirty = true;
    }
    if (g.trianglesDirty || !g.triangles) {
        if (g.triangles) device_->destroyBuffer(g.triangles);
        if (g.triCpu.empty()) g.triCpu = {0, 0};
        g.triangles = device_->createBuffer({g.triCpu.size() * 4, g.triCpu.data(), "gi triangles"});
        g.trianglesDirty = false;
    }
}

// Picks this update's probes: ones that just entered the volume first (they replace their contents), then the rest
// round-robin. `all` = every probe (captures converge from scratch).
void Renderer::giSchedule(float3 anchor, uint32_t budget, bool all) {
    GiState& g = gi_;
    const GiInt3 d = g.dims;
    const uint32_t perCascade = (uint32_t)(d.x * d.y * d.z);
    g.entries.clear();
    g.resets.clear();
    auto index = [&](int x, int y, int z) {
        auto w = [](int v, int n) { return ((v % n) + n) % n; };
        return (uint32_t)(w(x, d.x) + w(y, d.y) * d.x + w(z, d.z) * d.x * d.y);
    };
    for (int c = 0; c < g.cascades; ++c) {
        GiState::Cascade& cs = g.cascade[c];
        float s = g.spacing[c];
        GiInt3 o{floorDiv(anchor.x, s) - d.x / 2, floorDiv(anchor.y, s) - d.y / 2, floorDiv(anchor.z, s) - d.z / 2};
        if (cs.needFirst.size() != perCascade) {
            cs.needFirst.assign(perCascade, 1);
            cs.valid = false;
        }
        bool jump = !cs.valid || std::abs(o.x - cs.origin.x) >= d.x || std::abs(o.y - cs.origin.y) >= d.y ||
                    std::abs(o.z - cs.origin.z) >= d.z;
        if (jump) {
            cs.firstQueue.clear();
            for (uint32_t i = 0; i < perCascade; ++i) {
                cs.needFirst[i] = 1;
                cs.firstQueue.push_back(i);
                g.resets.insert(g.resets.end(), {(uint32_t)c, i, 0, 0});
            }
        } else if (o.x != cs.origin.x || o.y != cs.origin.y || o.z != cs.origin.z) {
            // Probes that entered the volume reuse the storage of the ones that left.
            for (int z = o.z; z < o.z + d.z; ++z)
                for (int y = o.y; y < o.y + d.y; ++y)
                    for (int x = o.x; x < o.x + d.x; ++x) {
                        bool inside = x >= cs.origin.x && x < cs.origin.x + d.x && y >= cs.origin.y &&
                                      y < cs.origin.y + d.y && z >= cs.origin.z && z < cs.origin.z + d.z;
                        if (inside) continue;
                        uint32_t i = index(x, y, z);
                        if (!cs.needFirst[i]) cs.firstQueue.push_back(i);
                        cs.needFirst[i] = 1;
                        g.resets.insert(g.resets.end(), {(uint32_t)c, i, 0, 0});
                    }
        }
        cs.origin = o;
        cs.valid = true;
    }
    auto firstFirst = [&] { // first updates (flag 1) at the front: they are drawn with their own blend factor
        std::vector<uint32_t> a, b;
        for (size_t i = 0; i < g.entries.size(); i += 4)
            (g.entries[i + 2] & 1 ? a : b).insert((g.entries[i + 2] & 1 ? a : b).end(), g.entries.begin() + i, g.entries.begin() + i + 4);
        a.insert(a.end(), b.begin(), b.end());
        g.entries.swap(a);
    };
    if (all) {
        for (int c = 0; c < g.cascades; ++c) {
            GiState::Cascade& cs = g.cascade[c];
            for (uint32_t i = 0; i < perCascade; ++i) {
                g.entries.insert(g.entries.end(), {(uint32_t)c, i, cs.needFirst[i] ? 1u : 0u, 0});
                cs.needFirst[i] = 0;
            }
            cs.firstQueue.clear();
        }
        firstFirst();
        return;
    }
    static const float kShare[3][3] = {{1, 0, 0}, {0.6f, 0.4f, 0}, {0.5f, 0.3f, 0.2f}};
    for (int c = 0; c < g.cascades; ++c) {
        GiState::Cascade& cs = g.cascade[c];
        uint32_t quota = std::min(perCascade, (uint32_t)std::lround(budget * kShare[g.cascades - 1][c]));
        uint32_t taken = 0;
        while (taken < quota && !cs.firstQueue.empty()) {
            uint32_t i = cs.firstQueue.back();
            cs.firstQueue.pop_back();
            if (!cs.needFirst[i]) continue;
            cs.needFirst[i] = 0;
            g.entries.insert(g.entries.end(), {(uint32_t)c, i, 1u, 0});
            taken++;
        }
        for (uint32_t k = 0; taken < quota && k < perCascade; ++k) {
            uint32_t i = cs.cursor;
            cs.cursor = (cs.cursor + 1) % perCascade;
            if (cs.needFirst[i]) continue; // queued above
            g.entries.insert(g.entries.end(), {(uint32_t)c, i, 0u, 0});
            taken++;
        }
    }
    firstFirst();
}

// Scene + scheduling + the GPU passes for one GI update. `iterations` > 0: update every probe that many times
// (captures); otherwise this frame's budget.
void Renderer::giUpdate(rhi::CommandList* cmd, const FrameConstants& fc, const FramePlan& plan, const Targets& t,
                        float3 anchor, const Environment& env, int iterations) {
    GiState& g = gi_;
    giConstants_ = GiConstants{};
    GiMode mode = settings_.gi.mode;
    bool hwReady = device_->info().rayTracing && giRtSet_[0];
    if (mode == GiMode::Auto) mode = hwReady ? GiMode::Hardware : GiMode::Software;
    if (mode == GiMode::Hardware && !hwReady) mode = GiMode::Software;
    if (mode == GiMode::Off || !giSet_[kGiIrradiance] || (mode == GiMode::Software && !giSet_[kGiTraceSoftware])) {
        g.active = false;
        g.status = mode == GiMode::Off ? "off" : "off (shaders failed to compile; see logs)";
        return;
    }
    bool hardware = mode == GiMode::Hardware;
    if (g.active && g.hardware != hardware) { // switching tracers: start the probes over
        for (auto& cs : g.cascade) cs.valid = false;
    }
    g.hardware = hardware;
    g.active = true;
    g.status = hardware ? "hardware ray tracing" : "software (terrain + boxes)";
    if (settings_.gi.mode == GiMode::Hardware && !hwReady) g.status += " (hardware unavailable)";

    // Resources.
    const GiInt3 d = g.dims;
    uint32_t tilesX = (uint32_t)(d.x * d.y), tilesY = (uint32_t)(d.z * g.cascades);
    bool fresh = !g.irradiance;
    if (fresh) {
        auto rt = [&](uint32_t w, uint32_t h, Format f, const char* label) {
            return device_->createTexture({.width = w, .height = h, .format = f, .renderTarget = true, .label = label});
        };
        g.irradiance = rt(tilesX * GiState::kIrrTile, tilesY * GiState::kIrrTile, Format::RGBA16_FLOAT, "gi irradiance");
        g.distance = rt(tilesX * GiState::kDistTile, tilesY * GiState::kDistTile, Format::RG16_FLOAT, "gi distance");
        g.trace = rt(GiState::kRays, GiState::kTraceRows, Format::RGBA16_FLOAT, "gi rays");
        for (auto& cs : g.cascade) cs.valid = false;
    }
    if (hardware && !g.tlas) g.tlas = device_->createTlas();
    if (fresh) {
        for (TextureHandle tex : {g.irradiance, g.distance}) {
            rhi::RenderPassDesc rp;
            rp.color = tex;
            rp.clear = true;
            cmd->beginRenderPass(rp);
            cmd->endRenderPass();
        }
    }

    giScene(plan, hardware);

    // Instances: 0 is the terrain, then every candidate with geometry.
    std::vector<GiInstanceGpu>& instances = g.instanceData;
    instances.clear();
    std::vector<rhi::TlasInstance> tlas;
    std::vector<GiBoxGpu> boxes;
    instances.push_back({0, kGiTerrain, 0, 0, {}});
    if (hardware && plan.terrain && g.terrainBlas) {
        rhi::TlasInstance ti{};
        ti.transform[0][0] = ti.transform[1][1] = ti.transform[2][2] = 1;
        ti.blas = g.terrainBlas;
        ti.userId = 0;
        tlas.push_back(ti);
    }
    struct BoxCand {
        float dist2;
        GiBoxGpu box;
    };
    std::vector<BoxCand> boxCands;
    g.frame++;
    uint32_t refits = 0;
    std::vector<rhi::BlasRefit> refitList;
    g.skinScratch.clear();
    for (const GiCandidate& c : plan.giCands) {
        auto it = g.models.find(c.model);
        if (it == g.models.end() || it->second.triCount == 0) continue;
        const GiState::ModelEntry& e = it->second;
        uint32_t id = (uint32_t)instances.size();
        GiInstanceGpu gi{e.triBase, (e.twoSided ? kGiTwoSided : 0u) | c.tintMode,
                         packRgba8({c.tint.x, c.tint.y, c.tint.z}), 0, float4{c.emissive.x, c.emissive.y, c.emissive.z, 0}};
        instances.push_back(gi);
        if (hardware) {
            if (!e.blas) continue;
            rhi::TlasInstance ti{};
            for (int r = 0; r < 3; ++r)
                for (int col = 0; col < 4; ++col) ti.transform[r][col] = c.world.m[col][r];
            ti.blas = e.blas;
            if (c.joints >= 0 && refits < kMaxSkinnedRefits) {
                float d = length(c.world.transformPoint((e.boundsMin + e.boundsMax) * 0.5f) - anchor);
                bool now = d < kSkinnedNear || ((g.frame + c.entity) & 1) == 0;
                if (d < kSkinnedFar)
                    if (rhi::AccelHandle sb = skinnedBlas(plan, c, now, refitList)) ti.blas = sb, refits += now;
            }
            ti.userId = id;
            tlas.push_back(ti);
        } else {
            // Software: the model's bounds as a box, if it is big enough to matter for bounce light.
            float3 he = (e.boundsMax - e.boundsMin) * 0.5f, ctr = (e.boundsMax + e.boundsMin) * 0.5f;
            float4x4 local;
            local.m[0][0] = std::max(he.x, 0.01f), local.m[1][1] = std::max(he.y, 0.01f), local.m[2][2] = std::max(he.z, 0.01f);
            local.m[3][0] = ctr.x, local.m[3][1] = ctr.y, local.m[3][2] = ctr.z;
            float4x4 M = c.world * local;
            if (length(he) * c.world.maxScale() < 1.5f) continue;
            float4x4 inv = inverse(M);
            float3 albedo{(e.albedo & 255) / 255.f, (e.albedo >> 8 & 255) / 255.f, (e.albedo >> 16 & 255) / 255.f};
            if (c.tintMode == kGiTintReplace) albedo = {c.tint.x, c.tint.y, c.tint.z};
            else if (c.tintMode == kGiTintMultiply) albedo = albedo * float3{c.tint.x, c.tint.y, c.tint.z};
            float3 wc = M.transformPoint({0, 0, 0});
            float3 dd = wc - anchor;
            boxCands.push_back({dot(dd, dd), {row(inv, 0), row(inv, 1), row(inv, 2), id, packRgba8(albedo), 0, 0}});
        }
    }
    if (!hardware) {
        constexpr size_t kMaxBoxes = 384; // the software tracer tests every box per ray
        if (boxCands.size() > kMaxBoxes) {
            std::nth_element(boxCands.begin(), boxCands.begin() + kMaxBoxes, boxCands.end(),
                             [](const BoxCand& a, const BoxCand& b) { return a.dist2 < b.dist2; });
            boxCands.resize(kMaxBoxes);
        }
        for (auto& b : boxCands) boxes.push_back(b.box);
        if (boxes.empty()) boxes.push_back({});
    }
    if (!refitList.empty()) {
        for (rhi::BlasRefit& r : refitList) r.positions = &g.skinScratch[(uintptr_t)r.positions].x;
        cmd->refitBlas(refitList.data(), (uint32_t)refitList.size());
    }
    // Animated characters that left the GI range (or stopped animating).
    for (auto it = g.skinned.begin(); it != g.skinned.end();) {
        if (it->second.lastFrame != g.frame) {
            device_->destroyAccel(it->second.blas);
            it = g.skinned.erase(it);
        } else {
            ++it;
        }
    }
    g.lastSkinned = refits;
    g.lastInstances = (uint32_t)instances.size() - 1;
    g.lastBoxes = hardware ? 0 : (uint32_t)boxCands.size();
    if (hardware) {
        // Rebuild the top level only when an instance moved, appeared or went away (most frames nothing does).
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) {
            for (size_t i = 0; i < n; ++i) h = (h ^ ((const uint8_t*)p)[i]) * 1099511628211ull;
        };
        for (const rhi::TlasInstance& ti : tlas) mix(&ti, sizeof ti);
        if (h != g.tlasHash || g.tlasCount != tlas.size()) {
            cmd->buildTlas(g.tlas, tlas.data(), (uint32_t)tlas.size());
            g.tlasHash = h;
            g.tlasCount = tlas.size();
            g.tlasBuilds++;
        }
    }
    cmd->mark("gi scene");

    // Lighting changed a lot (time of day jump, intensity edits): forget faster for a moment.
    int li = plan.stats.mainLight;
    float3 L = li == 0 ? env.sunDirection() : env.moonDirection();
    if (dot(L, g.lastLight) < 0.9995f || env.ambientIntensity != g.lastAmbient || env.sunIntensity != g.lastSunIntensity)
        g.fastFrames = 20;
    g.lastLight = L;
    g.lastAmbient = env.ambientIntensity;
    g.lastSunIntensity = env.sunIntensity;
    float hysteresis = g.fastFrames > 0 ? 0.6f : settings_.gi.hysteresis;
    if (g.fastFrames > 0) g.fastFrames--;

    uint32_t budget = hardware ? settings_.gi.probesPerFrame : settings_.gi.probesPerFrame / 4;
    giSchedule(anchor, budget, iterations > 0);
    g.lastProbes = (uint32_t)(g.entries.size() / 4);

    // Constants.
    GiConstants& gc = giConstants_;
    for (int c = 0; c < g.cascades; ++c) {
        float s = g.spacing[c];
        const GiInt3& o = g.cascade[c].origin;
        gc.cascadeA[c] = {o.x * s, o.y * s, o.z * s, s};
        gc.cascadeB[c] = {(float)o.x, (float)o.y, (float)o.z, s * 2.6f};
    }
    gc.dims = {(float)d.x, (float)d.y, (float)d.z, (float)g.cascades};
    gc.atlas = {(float)(tilesX * GiState::kIrrTile), (float)(tilesY * GiState::kIrrTile),
                (float)(tilesX * GiState::kDistTile), (float)(tilesY * GiState::kDistTile)};
    gc.params = {(float)GiState::kRays, kGiScale, 0.1f, 0.3f};
    gc.params2 = {1.f, hysteresis, 0.25f, (float)boxes.size()};

    // GPU: reset the state of probes that entered the volume, then trace and blend in chunks.
    float4 rayDirs[GiState::kRays] = {};
    // One quad per probe over its tile. Probes on their first update (at the front of `entries`) replace the tile
    // (k = 1); the rest blend with k = 1 - hysteresis.
    auto tilePass = [&](TextureHandle target, size_t pipe, const uint32_t* entries, uint32_t count, bool reset) {
        uint32_t firsts = 0;
        while (!reset && firsts < count && (entries[firsts * 4 + 2] & 1)) firsts++;
        rhi::RenderPassDesc rp;
        rp.color = target;
        rp.clear = false;
        cmd->beginRenderPass(rp);
        cmd->setPipeline(giSet_[pipe]);
        cmd->setCullMode(rhi::CullMode::None);
        bindCommon(cmd, fc, t);
        cmd->setData(2, entries, (size_t)count * 16);
        cmd->setData(6, rayDirs, sizeof rayDirs);
        cmd->setTexture(11, g.trace);
        GiConstants pc = gc;
        if (reset || firsts) {
            uint32_t n = reset ? count : firsts;
            pc.params3.x = 0;
            cmd->setData(1, &pc, sizeof pc);
            cmd->setBlendColor(1, 1, 1, 1);
            cmd->draw(6, n);
        }
        if (!reset && count > firsts) {
            float k = 1.f - pc.params2.y;
            pc.params3.x = (float)firsts;
            cmd->setData(1, &pc, sizeof pc);
            cmd->setBlendColor(k, k, k, k);
            cmd->draw(6, count - firsts);
        }
        cmd->endRenderPass();
    };
    for (size_t i = 0; i < g.resets.size() / 4; i += 65536) {
        uint32_t n = (uint32_t)std::min<size_t>(65536, g.resets.size() / 4 - i);
        tilePass(g.irradiance, kGiReset, g.resets.data() + i * 4, n, true);
    }
    std::mt19937 rng((uint32_t)(g.updates * 2654435761u + 12345));
    std::uniform_real_distribution<float> uni(0.f, 1.f);
    int passes = std::max(iterations, 1);
    for (int it = 0; it < passes; ++it) {
        if (iterations > 0) {
            gc.params2.y = (float)it / (float)(it + 1); // running mean over the iterations
            if (it > 0)
                for (size_t k = 2; k < g.entries.size(); k += 4) g.entries[k] = 0;
        }
        // A random rotation of the ray set each update (uniform random quaternion).
        float u1 = uni(rng), u2 = uni(rng) * 6.2831853f, u3 = uni(rng) * 6.2831853f;
        quat q{std::sqrt(1 - u1) * std::sin(u2), std::sqrt(1 - u1) * std::cos(u2), std::sqrt(u1) * std::sin(u3),
               std::sqrt(u1) * std::cos(u3)};
        gc.rayRotation = trs({0, 0, 0}, q, {1, 1, 1});
        for (uint32_t r = 0; r < GiState::kRays; ++r) { // spherical Fibonacci set, rotated
            float i = (float)r, n = (float)GiState::kRays;
            float phi = 6.2831853f * (i * 0.6180339887f - std::floor(i * 0.6180339887f));
            float cz = 1.f - (2.f * i + 1.f) / n, sz = std::sqrt(std::max(0.f, 1.f - cz * cz));
            float3 dir = normalize(gc.rayRotation.transformDir({std::cos(phi) * sz, std::sin(phi) * sz, cz}));
            rayDirs[r] = {dir.x, dir.y, dir.z, 0};
        }
        g.updates++;
        for (size_t first = 0; first < g.entries.size() / 4; first += GiState::kTraceRows) {
            uint32_t n = (uint32_t)std::min<size_t>(GiState::kTraceRows, g.entries.size() / 4 - first);
            const uint32_t* entries = g.entries.data() + first * 4;
            {
                rhi::RenderPassDesc rp;
                rp.color = g.trace;
                rp.clear = false;
                cmd->beginRenderPass(rp);
                cmd->setPipeline(hardware ? giRtSet_[0] : giSet_[kGiTraceSoftware]);
                cmd->setCullMode(rhi::CullMode::None);
                cmd->setViewport(0, 0, (float)GiState::kRays, (float)n);
                bindCommon(cmd, fc, t);
                cmd->setData(1, &gc, sizeof gc);
                cmd->setData(2, entries, (size_t)n * 16);
                cmd->setData(3, instances.data(), instances.size() * sizeof(GiInstanceGpu));
                cmd->setBuffer(4, g.triangles);
                TerrainConstants tc = plan.terrainConstants;
                if (!plan.terrain) tc.grid = {0, 0, 1, 0};
                cmd->setData(5, &tc, sizeof tc);
                cmd->setTexture(6, g.irradiance);
                cmd->setTexture(7, g.distance);
                cmd->setTexture(8, plan.terrain && terrainHeight_ ? terrainHeight_ : assets_->white());
                cmd->setTexture(9, plan.terrain && terrainNormal_ ? terrainNormal_ : assets_->white());
                cmd->setTexture(10, cloudShadowTexture());
                cmd->setData(6, rayDirs, sizeof rayDirs);
                if (hardware) cmd->setAccel(7, g.tlas);
                else cmd->setData(7, boxes.data(), boxes.size() * sizeof(GiBoxGpu));
                cmd->draw(3);
                cmd->endRenderPass();
            }
            cmd->mark("gi trace");
            tilePass(g.irradiance, kGiIrradiance, entries, n, false);
            cmd->mark("gi irradiance");
            tilePass(g.distance, kGiDistance, entries, n, false);
        }
    }
    gc.params2.y = hysteresis;
}

} // namespace kairn
