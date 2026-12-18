// Navigation: a tiled Recast navmesh streamed around the focus, and DetourCrowd agents driving characters.
//
// Tiles (32 m) are built from physics' static collision triangles. Collection runs on the main thread (physics is
// not thread-safe during a step); voxelizing and polygon building run on the job system. A tile is rebuilt when
// static geometry inside it changes (cell loads, edits, terrain rebuilds). Terrain triangles on a road surface
// (TerrainData::roadMask) become the "road" area, which costs 3x to walk and is skipped by random points, so
// pedestrians stay beside roads and cross them where it is short.
//
// Each frame every agent's crowd position is set to its character's real position, the crowd plans and avoids,
// and the crowd's velocity becomes the character's move input. The player is a crowd agent too (moved by its
// input), so AI characters step around it.
#include "ai/nav.h"

#include "assets/assets.h"
#include "core/jobs.h"
#include "core/log.h"
#include "physics/physics.h"
#include "water/water.h"
#include "world/props.h"
#include "world/world.h"

#include <DetourCommon.h>
#include <DetourCrowd.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <Recast.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

namespace kairn::nav {
namespace {

constexpr float kTile = 32.f;                     // tile size, m
constexpr float kCs = 0.25f, kCh = 0.2f;          // voxel size and height
constexpr float kAgentRadius = 0.35f, kAgentHeight = 1.8f, kAgentClimb = 0.45f, kMaxSlope = 45.f;
constexpr float kWaterDepth = 0.5f; // m: ground deeper than this under water is off the navmesh
constexpr float kBuildRadius = 112.f;             // tiles within this of the focus are built
constexpr float kDropRadius = 160.f;              // and dropped beyond this
constexpr int kMaxCrowd = 256;
constexpr float kCollectBudgetMs = 2.f;           // main-thread time for collecting tile geometry per frame
constexpr unsigned char kAreaGround = 1, kAreaRoad = 2;
constexpr unsigned short kFlagWalk = 1, kFlagRoad = 2;
constexpr float kRoadCost = 3.f;

int64_t key(int x, int z) { return ((int64_t)x << 32) | (uint32_t)z; }

struct TileState {
    uint64_t version = 0;   // bumped whenever a build is started; a result applies only if it matches
    bool building = false, loaded = false, dirty = false;
};

struct BuildResult {
    int x = 0, z = 0;
    uint64_t version = 0;
    unsigned char* data = nullptr;
    int size = 0;
    float ms = 0;
    int polys = 0;
};

struct State {
    dtNavMesh* mesh = nullptr;
    dtNavMeshQuery* query = nullptr;
    dtCrowd* crowd = nullptr;
    dtQueryFilter walk, sidewalk;  // all walkable (roads cost more), and roads excluded
    std::unordered_map<int64_t, TileState> tiles;
    std::mutex mtx;
    std::vector<BuildResult> done; // finished builds (guarded by mtx)
    std::atomic<int> inFlight{0};
    uint64_t nextVersion = 1;
    uint64_t waterRevision = 0;
    std::vector<uint64_t> owner;   // entity per crowd slot (0 = free)
    int player = -1;
    uint64_t playerId = 0;
    bool debug = false, debugDirty = false;
    float debugWait = 0;
    float buildMsAvg = 0;
    uint32_t polys = 0;
    std::shared_ptr<const TerrainData> terrain; // for road areas
    Stats stats;
} g;

std::mt19937 g_rng(1234);
float frand() { return std::uniform_real_distribution<float>(0.f, 1.f)(g_rng); }

void init() {
    if (g.mesh) return;
    g.mesh = dtAllocNavMesh();
    dtNavMeshParams p{};
    p.orig[0] = p.orig[1] = p.orig[2] = 0;
    p.tileWidth = p.tileHeight = kTile;
    p.maxTiles = 1024;  // loaded at once (10 bits)
    p.maxPolys = 4096;  // per tile (12 bits)
    if (dtStatusFailed(g.mesh->init(&p))) log::error("nav", "navmesh init failed");
    g.query = dtAllocNavMeshQuery();
    g.query->init(g.mesh, 4096);
    g.crowd = dtAllocCrowd();
    g.crowd->init(kMaxCrowd, 0.6f, g.mesh);
    g.owner.assign(kMaxCrowd, 0);
    for (dtQueryFilter* f : {&g.walk, &g.sidewalk}) {
        f->setIncludeFlags(kFlagWalk);
        f->setAreaCost(kAreaGround, 1.f);
        f->setAreaCost(kAreaRoad, kRoadCost);
    }
    g.sidewalk.setExcludeFlags(kFlagRoad);
    *g.crowd->getEditableFilter(0) = g.walk;
    dtObstacleAvoidanceParams oa;
    std::memcpy(&oa, g.crowd->getObstacleAvoidanceParams(0), sizeof oa);
    oa.velBias = 0.5f;
    oa.adaptiveDivs = 7;
    oa.adaptiveRings = 2;
    oa.adaptiveDepth = 3; // "good" quality from the Recast demo
    g.crowd->setObstacleAvoidanceParams(0, &oa);
}

// ---- tile building (worker threads) ----

BuildResult buildTile(int tx, int tz, uint64_t version, std::vector<float3> tris, std::vector<uint8_t> isTerrain,
                      std::shared_ptr<const TerrainData> terrain, std::vector<water::Extent> waters) {
    auto t0 = std::chrono::steady_clock::now();
    BuildResult r{tx, tz, version};
    size_t ntris = isTerrain.size();
    if (!ntris) return r;
    rcConfig cfg{};
    cfg.cs = kCs;
    cfg.ch = kCh;
    cfg.walkableSlopeAngle = kMaxSlope;
    cfg.walkableHeight = (int)std::ceil(kAgentHeight / kCh);
    cfg.walkableClimb = (int)std::floor(kAgentClimb / kCh);
    cfg.walkableRadius = (int)std::ceil(kAgentRadius / kCs);
    cfg.maxEdgeLen = (int)(4.f / kCs); // short edges: smaller polygons make A* corridors close to the shortest path
    cfg.maxSimplificationError = 1.3f;
    cfg.minRegionArea = 8 * 8;
    cfg.mergeRegionArea = 20 * 20;
    cfg.maxVertsPerPoly = 6;
    cfg.tileSize = (int)(kTile / kCs);
    cfg.borderSize = cfg.walkableRadius + 3;
    cfg.width = cfg.height = cfg.tileSize + cfg.borderSize * 2;
    cfg.detailSampleDist = 6 * kCs;
    cfg.detailSampleMaxError = 1 * kCh;
    float lo = 1e30f, hi = -1e30f;
    for (const float3& v : tris) lo = std::min(lo, v.y), hi = std::max(hi, v.y);
    cfg.bmin[0] = tx * kTile - cfg.borderSize * kCs;
    cfg.bmin[1] = lo - 1.f;
    cfg.bmin[2] = tz * kTile - cfg.borderSize * kCs;
    cfg.bmax[0] = (tx + 1) * kTile + cfg.borderSize * kCs;
    cfg.bmax[1] = hi + 1.f;
    cfg.bmax[2] = (tz + 1) * kTile + cfg.borderSize * kCs;

    std::vector<int> idx(ntris * 3);
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = (int)i;
    const float* verts = &tris[0].x;
    std::vector<unsigned char> areas(ntris, 0);
    rcContext ctx(false);
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, verts, (int)tris.size(), idx.data(), (int)ntris, areas.data());
    for (size_t i = 0; i < ntris; ++i) {
        if (!areas[i]) continue;
        areas[i] = kAreaGround;
        if (isTerrain[i] && terrain && !terrain->roadMask.empty()) {
            float3 c = (tris[i * 3] + tris[i * 3 + 1] + tris[i * 3 + 2]) * (1.f / 3.f);
            if (terrain->roadMaskAt(c.x, c.z) >= 200) areas[i] = kAreaRoad;
        }
        // Deeper than wading depth under water: not walkable (characters can swim there, the AI doesn't path it).
        float3 c = (tris[i * 3] + tris[i * 3 + 1] + tris[i * 3 + 2]) * (1.f / 3.f);
        for (const water::Extent& w : waters)
            if (std::abs(c.x - w.center.x) <= w.half.x && std::abs(c.z - w.center.y) <= w.half.y &&
                c.y < w.level - kWaterDepth) {
                areas[i] = 0;
                break;
            }
    }
    struct Free {
        rcHeightfield* hf = nullptr;
        rcCompactHeightfield* chf = nullptr;
        rcContourSet* cset = nullptr;
        rcPolyMesh* pmesh = nullptr;
        rcPolyMeshDetail* dmesh = nullptr;
        ~Free() {
            rcFreeHeightField(hf);
            rcFreeCompactHeightfield(chf);
            rcFreeContourSet(cset);
            rcFreePolyMesh(pmesh);
            rcFreePolyMeshDetail(dmesh);
        }
    } m;
    m.hf = rcAllocHeightfield();
    if (!rcCreateHeightfield(&ctx, *m.hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch)) return r;
    if (!rcRasterizeTriangles(&ctx, verts, (int)tris.size(), idx.data(), areas.data(), (int)ntris, *m.hf,
                              cfg.walkableClimb))
        return r;
    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *m.hf);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *m.hf);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *m.hf);
    m.chf = rcAllocCompactHeightfield();
    if (!rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *m.hf, *m.chf)) return r;
    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *m.chf)) return r;
    if (!rcBuildDistanceField(&ctx, *m.chf)) return r;
    if (!rcBuildRegions(&ctx, *m.chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea)) return r;
    m.cset = rcAllocContourSet();
    if (!rcBuildContours(&ctx, *m.chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *m.cset)) return r;
    if (m.cset->nconts == 0) return r;
    m.pmesh = rcAllocPolyMesh();
    if (!rcBuildPolyMesh(&ctx, *m.cset, cfg.maxVertsPerPoly, *m.pmesh)) return r;
    m.dmesh = rcAllocPolyMeshDetail();
    if (!rcBuildPolyMeshDetail(&ctx, *m.pmesh, *m.chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *m.dmesh))
        return r;
    if (m.pmesh->npolys == 0 || m.pmesh->nverts >= 0xffff) return r;
    for (int i = 0; i < m.pmesh->npolys; ++i) {
        unsigned char a = m.pmesh->areas[i];
        m.pmesh->flags[i] = a == kAreaRoad ? (kFlagWalk | kFlagRoad) : a ? kFlagWalk : 0;
    }
    dtNavMeshCreateParams p{};
    p.verts = m.pmesh->verts;
    p.vertCount = m.pmesh->nverts;
    p.polys = m.pmesh->polys;
    p.polyAreas = m.pmesh->areas;
    p.polyFlags = m.pmesh->flags;
    p.polyCount = m.pmesh->npolys;
    p.nvp = m.pmesh->nvp;
    p.detailMeshes = m.dmesh->meshes;
    p.detailVerts = m.dmesh->verts;
    p.detailVertsCount = m.dmesh->nverts;
    p.detailTris = m.dmesh->tris;
    p.detailTriCount = m.dmesh->ntris;
    p.walkableHeight = kAgentHeight;
    p.walkableRadius = kAgentRadius;
    p.walkableClimb = kAgentClimb;
    p.tileX = tx;
    p.tileY = tz;
    p.tileLayer = 0;
    rcVcopy(p.bmin, m.pmesh->bmin);
    rcVcopy(p.bmax, m.pmesh->bmax);
    p.cs = cfg.cs;
    p.ch = cfg.ch;
    p.buildBvTree = true;
    if (!dtCreateNavMeshData(&p, &r.data, &r.size)) r.data = nullptr, r.size = 0;
    r.polys = m.pmesh->npolys;
    r.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
}

void startBuild(Physics& physics, int tx, int tz, TileState& ts) {
    float border = (std::ceil(kAgentRadius / kCs) + 3) * kCs + 0.5f;
    std::vector<float3> tris;
    std::vector<uint8_t> terrainFlags;
    physics.collectStatic({tx * kTile - border, -5000.f, tz * kTile - border},
                          {(tx + 1) * kTile + border, 5000.f, (tz + 1) * kTile + border}, tris, terrainFlags);
    ts.version = g.nextVersion++;
    ts.building = true;
    ts.dirty = false;
    g.inFlight++;
    // Only the water bodies over this tile.
    std::vector<water::Extent> waters;
    for (const water::Extent& w : water::extents())
        if (w.center.x + w.half.x >= tx * kTile - border && w.center.x - w.half.x <= (tx + 1) * kTile + border &&
            w.center.y + w.half.y >= tz * kTile - border && w.center.y - w.half.y <= (tz + 1) * kTile + border)
            waters.push_back(w);
    jobs::submit([tx, tz, v = ts.version, tris = std::move(tris), flags = std::move(terrainFlags), t = g.terrain,
                  waters = std::move(waters)]() mutable {
        BuildResult r = buildTile(tx, tz, v, std::move(tris), std::move(flags), std::move(t), std::move(waters));
        std::lock_guard lock(g.mtx);
        g.done.push_back(r);
        g.inFlight--;
    });
}

void removeTile(int x, int z) {
    dtTileRef ref = g.mesh->getTileRefAt(x, z, 0);
    if (ref) g.mesh->removeTile(ref, nullptr, nullptr);
}

void streamTiles(World& world, Physics& physics, float3 focus) {
    g.terrain = world.terrain;
    // Static geometry changed: rebuild the tiles it touches.
    Physics::StaticChanges ch = physics.takeStaticChanges();
    if (water::extentsRevision() != g.waterRevision) { // water came, went or moved: rebuild (rare)
        g.waterRevision = water::extentsRevision();
        ch.all = true;
    }
    if (ch.all) {
        for (auto& [_, ts] : g.tiles) ts.dirty = true;
    } else {
        float border = 1.5f;
        for (auto& [lo, hi] : ch.boxes)
            for (int x = (int)std::floor((lo.x - border) / kTile); x <= (int)std::floor((hi.x + border) / kTile); ++x)
                for (int z = (int)std::floor((lo.z - border) / kTile); z <= (int)std::floor((hi.z + border) / kTile); ++z)
                    if (auto it = g.tiles.find(key(x, z)); it != g.tiles.end()) it->second.dirty = true;
    }
    // Apply finished builds.
    std::vector<BuildResult> done;
    {
        std::lock_guard lock(g.mtx);
        done.swap(g.done);
    }
    for (BuildResult& r : done) {
        auto it = g.tiles.find(key(r.x, r.z));
        if (it == g.tiles.end() || it->second.version != r.version) { // dropped or rebuilt since
            dtFree(r.data);
            continue;
        }
        TileState& ts = it->second;
        ts.building = false;
        ts.loaded = true;
        removeTile(r.x, r.z);
        if (r.data && dtStatusFailed(g.mesh->addTile(r.data, r.size, DT_TILE_FREE_DATA, 0, nullptr))) dtFree(r.data);
        if (r.ms > 0) g.buildMsAvg = g.buildMsAvg ? g.buildMsAvg * 0.9f + r.ms * 0.1f : r.ms;
        g.debugDirty = true;
    }
    // Drop far tiles.
    for (auto it = g.tiles.begin(); it != g.tiles.end();) {
        int x = (int)(it->first >> 32), z = (int)(int32_t)(uint32_t)it->first;
        float cx = (x + 0.5f) * kTile, cz = (z + 0.5f) * kTile;
        if (std::hypot(cx - focus.x, cz - focus.z) > kDropRadius) {
            removeTile(x, z);
            it = g.tiles.erase(it);
            g.debugDirty = true;
        } else {
            ++it;
        }
    }
    // Start builds, nearest first, within the main-thread budget.
    struct Want {
        int x, z;
        float d;
    };
    std::vector<Want> want;
    int r = (int)std::ceil(kBuildRadius / kTile);
    int fx = (int)std::floor(focus.x / kTile), fz = (int)std::floor(focus.z / kTile);
    for (int x = fx - r; x <= fx + r; ++x)
        for (int z = fz - r; z <= fz + r; ++z) {
            float d = std::hypot((x + 0.5f) * kTile - focus.x, (z + 0.5f) * kTile - focus.z);
            if (d > kBuildRadius + kTile * 0.71f) continue;
            auto it = g.tiles.find(key(x, z));
            bool need = it == g.tiles.end() || (it->second.dirty && !it->second.building);
            if (need) want.push_back({x, z, d});
        }
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) { return a.d < b.d; });
    auto t0 = std::chrono::steady_clock::now();
    int maxInFlight = (int)std::max(2u, jobs::workerCount() * 2);
    for (const Want& w : want) {
        if (g.inFlight >= maxInFlight) break;
        if (std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count() > kCollectBudgetMs) break;
        startBuild(physics, w.x, w.z, g.tiles[key(w.x, w.z)]);
    }
}

// ---- debug overlay ----

void updateDebug(World& world, Assets& assets, float dt) {
    flecs::entity e = world.find("navmesh_debug");
    if (!g.debug) {
        if (e) e.destruct();
        return;
    }
    g.debugWait -= dt;
    if (!g.debugDirty && e) return;
    if (g.debugWait > 0 && e) return;
    g.debugWait = 1.f;
    g.debugDirty = false;
    ModelData md;
    md.materials.resize(2);
    md.materials[0].baseColor = {0.1f, 0.9f, 0.3f, 1};
    md.materials[1].baseColor = {1.f, 0.5f, 0.1f, 1};
    for (auto& m : md.materials) {
        m.emissive = float3{m.baseColor.x, m.baseColor.y, m.baseColor.z} * 0.6f;
        m.metallic = 0;
        m.roughness = 1;
    }
    md.parts.resize(2);
    md.parts[0].material = 0;
    md.parts[1].material = 1;
    const dtNavMesh& nm = *g.mesh;
    for (int ti = 0; ti < nm.getMaxTiles(); ++ti) {
        const dtMeshTile* tile = nm.getTile(ti);
        if (!tile || !tile->header) continue;
        for (int pi = 0; pi < tile->header->polyCount; ++pi) {
            const dtPoly& p = tile->polys[pi];
            if (p.getType() == DT_POLYTYPE_OFFMESH_CONNECTION) continue;
            const dtPolyDetail& pd = tile->detailMeshes[pi];
            PartData& part = md.parts[p.getArea() == kAreaRoad ? 1 : 0];
            for (int j = 0; j < pd.triCount; ++j) {
                const unsigned char* t = &tile->detailTris[(pd.triBase + j) * 4];
                for (int k = 0; k < 3; ++k) {
                    const float* v = t[k] < p.vertCount ? &tile->verts[p.verts[t[k]] * 3]
                                                        : &tile->detailVerts[(pd.vertBase + t[k] - p.vertCount) * 3];
                    Vertex vx{};
                    vx.pos[0] = v[0], vx.pos[1] = v[1] + 0.06f, vx.pos[2] = v[2];
                    vx.normal[1] = 1;
                    part.indices.push_back((uint32_t)part.vertices.size());
                    part.vertices.push_back(vx);
                }
            }
        }
    }
    for (uint32_t i = 0; i < md.parts.size(); ++i)
        if (!md.parts[i].vertices.empty()) md.nodes.push_back({i, float4x4{}});
    if (md.nodes.empty()) return;
    assets.setGenerated("#navmesh", std::move(md));
    if (!e) {
        e = world.spawn("navmesh_debug");
        applyProps(world, e, {{"model", "#navmesh"}, {"pos", {0, 0, 0}}});
    }
}

// ---- agents ----

dtCrowdAgentParams agentParams(float speed) {
    dtCrowdAgentParams ap{};
    ap.radius = kAgentRadius;
    ap.height = kAgentHeight;
    ap.maxAcceleration = 8.f;
    ap.maxSpeed = speed;
    ap.collisionQueryRange = kAgentRadius * 12.f;
    ap.pathOptimizationRange = kAgentRadius * 30.f;
    ap.updateFlags = DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OPTIMIZE_VIS | DT_CROWD_OPTIMIZE_TOPO |
                     DT_CROWD_OBSTACLE_AVOIDANCE | DT_CROWD_SEPARATION;
    ap.obstacleAvoidanceType = 0;
    ap.separationWeight = 1.5f;
    ap.queryFilterType = 0;
    return ap;
}

bool onMesh(float3 p, dtPolyRef* ref = nullptr, float3* snapped = nullptr, float reachY = 2.f) {
    if (!g.query) return false;
    const float ext[3] = {1.f, reachY, 1.f};
    dtPolyRef r = 0;
    float pt[3];
    g.query->findNearestPoly(&p.x, ext, &g.walk, &r, pt);
    if (!r) return false;
    if (ref) *ref = r;
    if (snapped) *snapped = {pt[0], pt[1], pt[2]};
    return true;
}

void removeAgent(int idx) {
    if (idx < 0) return;
    g.crowd->removeAgent(idx);
    g.owner[idx] = 0;
}

int addAgent(uint64_t id, float3 pos, float speed) {
    if (!onMesh(pos)) return -1;
    dtCrowdAgentParams ap = agentParams(speed);
    int idx = g.crowd->addAgent(&pos.x, &ap);
    if (idx >= 0) g.owner[idx] = id;
    return idx;
}

float2 xz(float3 v) { return {v.x, v.z}; }
float len2(float2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }

Stats g_stats;

} // namespace

const Stats& stats() { return g_stats; }
void setDebug(bool on) {
    g.debug = on;
    g.debugDirty = true;
    g.debugWait = 0;
}
bool debug() { return g.debug; }

std::string moveTo(World& world, uint64_t id, float3 goal, float speed) {
    flecs::entity e(world.ecs(), id);
    const Character* c = e.try_get<Character>();
    if (!c) return "has no character to walk with (add \"character\": {} to it)";
    if (c->player) return "is the player (its input moves it)";
    NavAgent a = e.has<NavAgent>() ? e.get<NavAgent>() : NavAgent{};
    a.goal = goal;
    a.speed = std::max(0.1f, speed);
    a.active = true;
    a.arrived = a.stuck = false;
    a.stuckTime = 0;
    a.plan = true;
    a.path = {goal};
    a.corner = 0;
    if (const Transform* t = e.try_get<Transform>()) a.lastPos = t->pos;
    e.set<NavAgent>(std::move(a));
    return "";
}

void stop(World& world, uint64_t id) {
    flecs::entity e(world.ecs(), id);
    if (NavAgent* a = e.try_get_mut<NavAgent>()) {
        a->active = false;
        a->plan = false;
        if (a->path.empty()) a->path = {a->goal}; // marks "halt once" for update()
        if (a->crowd >= 0 && g.crowd) g.crowd->resetMoveTarget(a->crowd);
    }
}

bool nearestPoint(float3 p, float reach, float3& out) { return onMesh(p, nullptr, &out, reach); }

float3 randomPoint(World& world, float3 center, float radius, bool roads) {
    if (g.query) {
        const dtQueryFilter& f = roads ? g.walk : g.sidewalk;
        const float ext[3] = {4.f, 4.f, 4.f};
        dtPolyRef start = 0, ref = 0;
        float near[3], pt[3];
        g.query->findNearestPoly(&center.x, ext, &f, &start, near);
        for (int attempt = 0; start && attempt < 8; ++attempt)
            if (dtStatusSucceed(g.query->findRandomPointAroundCircle(start, near, radius, &f, frand, &ref, pt)) && ref &&
                std::hypot(pt[0] - center.x, pt[2] - center.z) <= radius * 1.5f)
                return {pt[0], pt[1], pt[2]};
    }
    float r = radius * std::sqrt(frand()), ang = frand() * 6.2831853f;
    float3 p{center.x + r * std::cos(ang), center.y, center.z + r * std::sin(ang)};
    if (world.terrain && world.terrain->contains(p.x, p.z)) p.y = world.terrain->heightAt(p.x, p.z);
    return p;
}

bool findPath(float3 a, float3 b, std::vector<float3>* out) {
    dtPolyRef ra = 0, rb = 0;
    float3 pa, pb;
    if (!onMesh(a, &ra, &pa) || !onMesh(b, &rb, &pb)) return false;
    dtPolyRef polys[256];
    int n = 0;
    g.query->findPath(ra, rb, &pa.x, &pb.x, &g.walk, polys, &n, 256);
    if (!n || polys[n - 1] != rb) return false;
    if (out) {
        float pts[64 * 3];
        int np = 0;
        g.query->findStraightPath(&pa.x, &pb.x, polys, n, pts, nullptr, nullptr, &np, 64);
        out->clear();
        for (int i = 0; i < np; ++i) out->push_back({pts[i * 3], pts[i * 3 + 1], pts[i * 3 + 2]});
    }
    return true;
}

void update(World& world, Physics& physics, Assets& assets, float3 focus, float dt) {
    auto tStart = std::chrono::steady_clock::now();
    init();
    streamTiles(world, physics, focus);
    updateDebug(world, assets, dt);

    Stats st;
    std::vector<bool> seen(kMaxCrowd, false);

    // The player: a crowd agent moved by its own input, so AI characters steer around it.
    uint64_t playerId = 0;
    float3 playerPos;
    world.ecs().each([&](flecs::entity e, const Character& c, const Transform& t) {
        if (c.player && !playerId) playerId = e.id(), playerPos = t.pos;
    });
    if (playerId != g.playerId || (g.player >= 0 && g.crowd->getAgent(g.player)->state == DT_CROWDAGENT_STATE_INVALID)) {
        removeAgent(g.player);
        g.player = -1;
        g.playerId = playerId;
    }
    if (playerId && g.player < 0) g.player = addAgent(playerId, playerPos, 7.5f);
    if (g.player >= 0) {
        seen[g.player] = true;
        dtCrowdAgent* ag = g.crowd->getEditableAgent(g.player);
        dtVcopy(ag->npos, &playerPos.x);
        CharacterState cs = physics.character(playerId);
        float v[3] = {cs.velocity.x, 0, cs.velocity.z};
        g.crowd->requestMoveVelocity(g.player, v);
    }

    // AI agents: sync crowd positions to their characters, start new plans.
    struct Live {
        flecs::entity e;
        NavAgent* a;
        const Character* c;
        float3 pos;
        bool simple; // Simplified: the crowd moves it (no character controller)
    };
    std::vector<Live> live;
    world.ecs().each([&](flecs::entity e, NavAgent& a, const Character& c, const Transform& t) {
        st.agents++;
        if (c.player) return;
        bool simple = e.has<Simplified>();
        live.push_back({e, &a, &c, t.pos, simple});
        if (a.crowd >= 0 && (g.owner[a.crowd] != e.id() || g.crowd->getAgent(a.crowd)->state == DT_CROWDAGENT_STATE_INVALID)) {
            if (g.owner[a.crowd] == e.id()) removeAgent(a.crowd);
            a.crowd = -1;
        }
        if (a.crowd < 0) {
            a.crowd = addAgent(e.id(), t.pos, a.speed);
            if (a.crowd >= 0 && a.active) a.plan = true;
        }
        if (a.crowd >= 0) {
            seen[a.crowd] = true;
            dtCrowdAgent* ag = g.crowd->getEditableAgent(a.crowd);
            float3 d = t.pos - float3{ag->npos[0], ag->npos[1], ag->npos[2]};
            if (simple ? std::hypot(d.x, d.z) > 0.5f || std::abs(d.y) > 1.f : length(d) > 2.f) { // teleported: re-place on the navmesh
                removeAgent(a.crowd);
                a.crowd = addAgent(e.id(), t.pos, a.speed);
                if (a.crowd < 0) return;
                seen[a.crowd] = true;
                if (a.active) a.plan = true;
                ag = g.crowd->getEditableAgent(a.crowd);
            }
            if (!simple) dtVcopy(ag->npos, &t.pos.x); // a simplified agent's crowd position is where it is
            if (ag->params.maxSpeed != a.speed) {
                dtCrowdAgentParams ap = ag->params;
                ap.maxSpeed = a.speed;
                g.crowd->updateAgentParameters(a.crowd, &ap);
            }
        }
        if (a.plan && a.active) {
            a.plan = false;
            dtPolyRef ref = 0;
            float3 target;
            a.offMesh = a.crowd < 0 || !onMesh(a.goal, &ref, &target, 3.f);
            if (!a.offMesh) g.crowd->requestMoveTarget(a.crowd, ref, &target.x);
            else if (a.crowd >= 0) g.crowd->resetMoveTarget(a.crowd);
        }
    });
    // Crowd slots whose entity is gone.
    for (int i = 0; i < kMaxCrowd; ++i)
        if (g.owner[i] && !seen[i]) removeAgent(i);
    if (g.player >= 0 && !seen[g.player]) g.player = -1;

    g.crowd->update(dt, nullptr);

    // Steering -> character controls.
    for (Live& l : live) {
        NavAgent& a = *l.a;
        uint64_t id = l.e.id();
        // A simplified agent goes where the crowd steers it (or straight, off the navmesh); its Transform is written
        // here, and the crowd's position follows it (the sync above leaves it alone).
        auto moveSimple = [&](float2 v, float dt) {
            Transform t = l.e.get<Transform>();
            const dtCrowdAgent* ag = a.crowd >= 0 ? g.crowd->getAgent(a.crowd) : nullptr;
            if (ag && !a.offMesh) t.pos = {ag->npos[0], ag->npos[1], ag->npos[2]};
            else t.pos = t.pos + float3{v.x, 0, v.y} * dt;
            // On the ground: the navmesh's height is a few tenths off; the terrain is exact where it is the floor.
            if (world.terrain && world.terrain->contains(t.pos.x, t.pos.z))
                if (float h = world.terrain->heightAt(t.pos.x, t.pos.z); std::abs(h - t.pos.y) < 0.6f) t.pos.y = h;
            if (len2(v) > 0.2f) {
                float yaw = std::atan2(-v.x, -v.y) * kRadToDeg, cur = eulerFromQuat(t.rot).y;
                float dy = std::remainder(yaw - cur, 360.f);
                t.rot = quatFromEuler({0, cur + dy * std::min(1.f, dt * 6.f), 0});
            }
            l.e.set<Transform>(t);
            l.pos = t.pos;
        };
        if (!a.active) {
            if (!a.path.empty()) { // just stopped: halt once, then leave the character to scripts
                a.path.clear();
                physics.control(id, {});
            }
            if (l.simple && a.crowd >= 0) moveSimple({0, 0}, dt);
            continue;
        }
        st.moving++;
        float distGoal = len2(xz(a.goal) - xz(l.pos));
        auto halt = [&](bool arrived, bool stuck) {
            a.active = false;
            a.arrived = arrived;
            a.stuck = stuck;
            a.path.clear();
            if (a.crowd >= 0) g.crowd->resetMoveTarget(a.crowd);
            physics.control(id, {});
            if (l.simple && a.crowd >= 0) { // stand still where it is
                dtCrowdAgent* ag = g.crowd->getEditableAgent(a.crowd);
                dtVset(ag->vel, 0, 0, 0);
                dtVset(ag->nvel, 0, 0, 0);
            }
        };
        if (distGoal < a.radius) {
            halt(true, false);
            continue;
        }
        float maxSpeed = std::max(l.c->speed, 0.1f);
        float sprintSpeed = std::max(l.c->sprintSpeed, maxSpeed); // above walking pace: sprint, scaled to the speed asked
        CharacterControl ctl;
        const dtCrowdAgent* ag = a.crowd >= 0 ? g.crowd->getAgent(a.crowd) : nullptr;
        if (ag && !a.offMesh) {
            if (ag->targetState == DT_CROWDAGENT_TARGET_FAILED) {
                halt(false, true);
                continue;
            }
            float2 v{ag->nvel[0], ag->nvel[2]};
            if (distGoal < 1.2f && len2(v) < 0.05f) { // the crowd considers it there (a slight overshoot)
                halt(true, false);
                continue;
            }
            if (distGoal < 1.5f) v = v * std::clamp(distGoal / 1.5f, 0.35f, 1.f); // ease into the goal
            if (l.simple) moveSimple(v, dt);
            float sp = len2(v);
            ctl.sprint = sp > maxSpeed + 0.01f;
            float k = ctl.sprint ? std::min(1.f / sprintSpeed, 1.f / std::max(sp, 1e-4f)) : 1.f / maxSpeed;
            ctl.move = {v.x * k, v.y * k};
        } else { // off the navmesh: straight at the goal
            while (a.corner + 1 < a.path.size() && len2(xz(a.path[a.corner]) - xz(l.pos)) < 0.6f) a.corner++;
            float3 target = a.path.empty() ? a.goal : a.path[a.corner];
            float2 dir = xz(target) - xz(l.pos);
            float d = std::max(len2(dir), 1e-4f);
            float speed = a.speed * std::clamp(distGoal / 1.5f, 0.35f, 1.f);
            float k = std::min(speed / maxSpeed, 1.f);
            ctl.sprint = speed > maxSpeed + 0.01f;
            if (ctl.sprint) k = std::min(speed / sprintSpeed, 1.f);
            ctl.move = {dir.x / d * k, dir.y / d * k};
            if (l.simple) moveSimple(float2{dir.x / d * speed, dir.y / d * speed}, dt);
        }
        if (!l.simple) physics.control(id, ctl);

        // Stuck: almost no progress for 3 s.
        float moved = len2(xz(l.pos) - xz(a.lastPos));
        a.lastPos = l.pos;
        if (dt > 0 && moved / dt < 0.12f * a.speed) a.stuckTime += dt;
        else a.stuckTime = std::max(0.f, a.stuckTime - dt);
        if (a.stuckTime > 3.f) halt(false, true);
    }
    world.ecs().each([&](const NavAgent& a) { st.stuck += a.stuck; });

    uint32_t tiles = 0, building = 0;
    for (auto& [_, ts] : g.tiles) tiles += ts.loaded, building += ts.building;
    uint32_t polys = 0;
    for (int ti = 0; ti < g.mesh->getMaxTiles(); ++ti)
        if (const dtMeshTile* t = ((const dtNavMesh*)g.mesh)->getTile(ti); t && t->header) polys += t->header->polyCount;
    st.tiles = tiles;
    st.building = building;
    st.polys = polys;
    st.buildMs = g.buildMsAvg;
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tStart).count();
    st.ms = g_stats.ms * 0.9f + ms * 0.1f;
    g_stats = st;
}

void shutdown() {
    while (g.inFlight > 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    {
        std::lock_guard lock(g.mtx);
        for (auto& r : g.done) dtFree(r.data);
        g.done.clear();
    }
    dtFreeCrowd(g.crowd);
    dtFreeNavMeshQuery(g.query);
    dtFreeNavMesh(g.mesh);
    g.crowd = nullptr;
    g.query = nullptr;
    g.mesh = nullptr;
    g.tiles.clear();
}

} // namespace kairn::nav
