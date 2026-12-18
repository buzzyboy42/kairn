#include "world/streaming.h"

#include "assets/assets.h"
#include "core/log.h"
#include "world/props.h"
#include "world/world.h"

#include <chrono>
#include <meshoptimizer.h>
#include <format>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;
using ojson = nlohmann::ordered_json;

namespace kairn {
namespace {

double nowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t splitmix(uint64_t& s) {
    uint64_t z = (s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
float rand01(uint64_t& s) { return (splitmix(s) >> 40) * (1.f / 16777216.f); }

bool parseCellName(const std::string& stem, int& cx, int& cz) {
    auto us = stem.find('_');
    if (us == std::string::npos) return false;
    try {
        size_t a = 0, b = 0;
        cx = std::stoi(stem.substr(0, us), &a);
        cz = std::stoi(stem.substr(us + 1), &b);
        return a == us && b == stem.size() - us - 1;
    } catch (...) {
        return false;
    }
}

// Rotation that takes +Y to n, then yaw around n.
quat alignTo(float3 n, float yawDeg) {
    quat yaw = quatFromEuler({0, yawDeg, 0});
    float3 up{0, 1, 0};
    float d = dot(up, n);
    if (d > 0.9999f) return yaw;
    float3 axis = normalize(cross(up, n));
    float angle = std::acos(std::clamp(d, -1.f, 1.f));
    float s = std::sin(angle * 0.5f);
    quat tilt{axis.x * s, axis.y * s, axis.z * s, std::cos(angle * 0.5f)};
    return tilt * yaw;
}

} // namespace

void Streaming::setProject(const fs::path& projectDir) {
    projectDir_ = projectDir;
    cellDir_ = projectDir / "world" / "cells";
    files_.clear();
    std::error_code ec;
    if (fs::is_directory(cellDir_, ec))
        for (auto& e : fs::directory_iterator(cellDir_, ec)) {
            int cx, cz;
            if (e.path().extension() == ".json" && parseCellName(e.path().stem().string(), cx, cz)) files_.insert({cx, cz});
        }
}

bool Streaming::active(const World& world) const {
    return world.streaming.has_value() || !files_.empty() || (world.terrainDesc && !world.terrainDesc->scatter.empty());
}

Streaming::CellKey Streaming::cellAt(float x, float z) const {
    return {(int)std::floor(x / settings_.cellSize), (int)std::floor(z / settings_.cellSize)};
}

fs::path Streaming::cellFile(CellKey c) const { return cellDir_ / std::format("{}_{}.json", c.first, c.second); }
std::string Streaming::cellName(CellKey c) const { return std::format("world/cells/{}_{}.json", c.first, c.second); }

std::optional<Streaming::CellKey> Streaming::cellOf(const std::string& name) const {
    auto it = nameToCell_.find(name);
    if (it == nameToCell_.end()) return std::nullopt;
    return it->second;
}

void Streaming::onFileChanged(const fs::path& p) {
    std::error_code ec;
    if (cellDir_.empty() || p.extension() != ".json" || !fs::equivalent(p.parent_path(), cellDir_, ec)) return;
    int cx, cz;
    if (!parseCellName(p.stem().string(), cx, cz)) {
        log::warn("streaming", "{}: cell files are named <cx>_<cz>.json (e.g. 3_-2.json); ignored", p.filename().string());
        return;
    }
    ++filesRevision_;
    if (fs::exists(p, ec)) files_.insert({cx, cz});
    else files_.erase({cx, cz});
    if (auto it = cells_.find({cx, cz}); it != cells_.end()) it->second.stale = true;
}

void Streaming::forget() {
    for (auto& [_, c] : cells_)
        if (c.job.valid()) c.job.wait();
    cells_.clear();
    nameToCell_.clear();
}

void Streaming::unload(World& world, CellKey key, Cell& c) {
    for (uint64_t id : c.entities) {
        flecs::entity e(world.ecs(), id);
        if (e.is_alive()) e.destruct();
    }
    for (const std::string& n : c.names) {
        auto it = nameToCell_.find(n);
        if (it != nameToCell_.end() && it->second == key) nameToCell_.erase(it);
    }
    c.entities.clear();
    c.names.clear();
}

// Applies queued entities until `deadline`; returns true when the cell is fully applied.
bool Streaming::applySome(World& world, CellKey key, Cell& c, double deadline) {
    const std::string file = cellName(key);
    auto& ents = c.data.entities;
    size_t k = 0;
    for (auto it = ents.begin(); it != ents.end(); ++it, ++k) {
        if (k < c.nextFile) continue;
        if ((k & 15) == 0 && nowMs() > deadline) {
            c.nextFile = k;
            return false;
        }
        const std::string& name = it.key();
        if (flecs::entity existing = world.find(name)) {
            log::write(log::Level::Error, "streaming",
                       std::format("entity '{}' already exists (names must be unique across the scene and all cells); "
                                   "skipped", name),
                       file);
            continue;
        }
        flecs::entity e = world.spawn(name);
        std::string err = applyProps(world, e, json(it.value()));
        if (!err.empty()) {
            log::write(log::Level::Error, "streaming", "entity '" + name + "': " + err, file);
            e.destruct();
            continue;
        }
        e.set<CellOwned>({key.first, key.second, false});
        c.entities.push_back(e.id());
        c.names.push_back(name);
        nameToCell_[name] = key;
    }
    c.nextFile = k;
    const auto& rules = scatterRules_;
    for (; c.nextScatter < c.data.scatter.size(); ++c.nextScatter) {
        if ((c.nextScatter & 63) == 0 && nowMs() > deadline) return false;
        const ScatterInstance& si = c.data.scatter[c.nextScatter];
        if (si.rule >= rules.size()) continue;
        const ScatterRule& r = rules[si.rule];
        flecs::entity e = world.ecs().entity();
        e.set<Transform>({si.pos, si.rot, {si.scale, si.scale, si.scale}});
        e.set<ModelRef>({r.model});
        if (r.body) e.set<Body>(*r.body);
        e.set<CellOwned>({key.first, key.second, true});
        c.entities.push_back(e.id());
    }
    return true;
}

Streaming::LoadResult Streaming::loadCell(CellKey k, bool hasFile, const fs::path& file, float cs,
                                          std::shared_ptr<const TerrainData> terrain,
                                          const std::vector<ScatterRule>& rulesCopy) {
    LoadResult r;
    if (hasFile) {
        std::ifstream in(file);
        std::stringstream ss;
        ss << in.rdbuf();
        try {
            ojson doc = ojson::parse(ss.str(), nullptr, true, /*ignore_comments=*/true);
            if (!doc.is_object() || (doc.contains("entities") && !doc["entities"].is_object()))
                r.error = "a cell file is {\"entities\": {\"<name>\": {props}, ...}}";
            else if (doc.contains("entities"))
                r.entities = doc["entities"];
            for (auto& [key, _] : doc.items())
                if (key != "entities") r.error = "unknown top-level key '" + key + "' (cell files only have \"entities\")";
        } catch (const std::exception& e) {
            std::string msg = e.what();
            if (auto p = msg.find("] "); p != std::string::npos) msg = msg.substr(p + 2);
            r.error = "invalid JSON: " + msg;
        }
    }
    if (terrain && !rulesCopy.empty()) {
        const TerrainData& t = *terrain;
        float x0 = k.first * cs, z0 = k.second * cs;
        for (size_t ri = 0; ri < rulesCopy.size(); ++ri) {
            const ScatterRule& rule = rulesCopy[ri];
            uint64_t seed = (uint64_t)(uint32_t)k.first * 0x9E3779B1ull ^ (uint64_t)(uint32_t)k.second * 0x85EBCA77ull ^
                            (ri + 1) * 0xC2B2AE3Dull ^ (uint64_t)rule.seed << 32;
            int count = std::min(50000, (int)std::lround(rule.density * cs * cs / 100.f));
            float cosMax = std::cos(rule.slopeMax * kDegToRad);
            for (int i = 0; i < count; ++i) {
                float x = x0 + rand01(seed) * cs, z = z0 + rand01(seed) * cs;
                float keep = rand01(seed), yaw = rand01(seed) * 360.f, sc = rand01(seed);
                if (!t.contains(x, z)) continue;
                if (rule.cluster > 0) {
                    float m = terrainNoise(x / 90.f, z / 90.f, 977 + (uint32_t)ri * 31 + rule.seed) * 0.5f + 0.5f;
                    float threshold = rule.cluster * 0.55f;
                    float p = std::clamp((m - threshold) / 0.2f, 0.f, 1.f);
                    if (keep > p) continue;
                }
                float h = t.heightAt(x, z);
                if (h < rule.heightRange.x || h > rule.heightRange.y) continue;
                float3 n = t.normalAt(x, z);
                if (n.y < cosMax) continue;
                bool inFlat = false;
                for (const TerrainFlat& f : t.desc.flats) {
                    float dx = x - f.pos.x, dz = z - f.pos.y;
                    float r = f.radius + f.falloff * 0.5f;
                    if (dx * dx + dz * dz < r * r) inFlat = true;
                }
                if (inFlat || t.roadMaskAt(x, z) > 0) continue;
                float s = rule.scale.x + (rule.scale.y - rule.scale.x) * sc;
                quat q = rule.align ? alignTo(n, yaw) : quatFromEuler({0, yaw, 0});
                r.scatter.push_back({(uint16_t)ri, {x, h - rule.sink * s, z}, q, s});
            }
        }
    }
    return r;
}

void Streaming::update(World& world, float3 focus, bool wait) {
    double start = nowMs();
    StreamingSettings want = world.streaming.value_or(StreamingSettings{});
    std::vector<ScatterRule> rules = world.terrainDesc ? world.terrainDesc->scatter : std::vector<ScatterRule>{};
    bool scatterChanged = !(rules == scatterRules_) || terrain_ != world.terrain;
    if (!active(world)) {
        clearProxies(world);
        hlodBuilt_.reset();
        for (auto& [k, c] : cells_) {
            if (c.job.valid()) c.job.wait();
            unload(world, k, c);
        }
        cells_.clear();
        scatterRules_ = rules;
        terrain_ = world.terrain;
        return;
    }
    // Settings, scatter rules or terrain changed: everything reloads (cheap compared to the edit itself).
    if (!(want == settings_) || scatterChanged) {
        if (!(want == settings_)) settings_ = want;
        for (auto& [k, c] : cells_) c.stale = true;
        // Rules/terrain that loading jobs must use; set after old cells are dropped below.
    }

    float size = settings_.cellSize, radius = settings_.radius;
    auto cellDist = [&](CellKey k) {
        float x0 = k.first * size, z0 = k.second * size;
        float dx = std::max({x0 - focus.x, 0.f, focus.x - (x0 + size)});
        float dz = std::max({z0 - focus.z, 0.f, focus.z - (z0 + size)});
        return std::sqrt(dx * dx + dz * dz);
    };

    // Drop stale cells (changed files, new rules) and cells that are now far away.
    double budgetEnd = start + (wait ? 1e9 : settings_.budgetMs);
    for (auto it = cells_.begin(); it != cells_.end();) {
        Cell& c = it->second;
        bool far = cellDist(it->first) > radius + size * 0.5f;
        if (c.stale || far) {
            if (c.job.valid()) c.job.wait(); // loading jobs are short (one cell)
            unload(world, it->first, c);
            it = cells_.erase(it);
        } else {
            ++it;
        }
    }
    scatterRules_ = rules;
    terrain_ = world.terrain;

    // Wanted cells, nearest first.
    std::vector<std::pair<float, CellKey>> wanted;
    CellKey c0 = cellAt(focus.x - radius, focus.z - radius), c1 = cellAt(focus.x + radius, focus.z + radius);
    const TerrainData* td = terrain_.get();
    for (int cz = c0.second; cz <= c1.second; ++cz)
        for (int cx = c0.first; cx <= c1.first; ++cx) {
            CellKey k{cx, cz};
            float d = cellDist(k);
            if (d > radius || cells_.count(k)) continue;
            bool hasScatter = false;
            if (td && !scatterRules_.empty()) {
                float x0 = cx * size, z0 = cz * size, ext = td->desc.spacing * (td->n - 1);
                hasScatter = x0 < td->origin.x + ext && x0 + size > td->origin.x && z0 < td->origin.y + ext &&
                             z0 + size > td->origin.y;
            }
            if (files_.count(k) || hasScatter) wanted.push_back({d, k});
        }
    std::sort(wanted.begin(), wanted.end());

    // Start loads (a few at a time; all at once when waiting).
    size_t inFlight = 0;
    for (auto& [_, c] : cells_) inFlight += c.state == Cell::Loading;
    for (auto& [d, k] : wanted) {
        if (!wait && inFlight >= 4) break;
        Cell& c = cells_[k];
        bool hasFile = files_.count(k) > 0;
        fs::path file = cellFile(k);
        std::string display = cellName(k);
        float cs = size;
        auto terrain = terrain_;
        auto rulesCopy = scatterRules_;
        c.job = std::async(std::launch::async, [=]() { return loadCell(k, hasFile, file, cs, terrain, rulesCopy); });
        c.state = Cell::Loading;
        ++inFlight;
    }

    // Collect finished loads and apply within the budget (nearest cells first).
    std::vector<std::pair<float, CellKey>> order;
    for (auto& [k, c] : cells_) order.push_back({cellDist(k), k});
    std::sort(order.begin(), order.end());
    for (auto& [d, k] : order) {
        Cell& c = cells_[k];
        if (c.state == Cell::Loading) {
            if (!wait && c.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) continue;
            c.data = c.job.get();
            if (!c.data.error.empty()) log::write(log::Level::Error, "streaming", c.data.error, cellName(k));
            c.state = Cell::Applying;
        }
        if (c.state == Cell::Applying) {
            if (nowMs() > budgetEnd) break;
            if (applySome(world, k, c, budgetEnd)) {
                c.state = Cell::Loaded;
                c.data = {}; // free the parsed JSON and placements
            }
        }
    }

    updateHlod(world);

    double ms = nowMs() - start;
    lastApplyMs_ = ms;
    double t = start / 1000.0;
    if (ms > 0.5) applyHistory_.push_back({t, ms});
    while (!applyHistory_.empty() && applyHistory_.front().first < t - 10) applyHistory_.erase(applyHistory_.begin());
}

// --- HLOD --------------------------------------------------------------------------------------------------------

void Streaming::clearProxies(World& world) {
    for (auto& [k, id] : proxies_) {
        flecs::entity e(world.ecs(), id);
        if (e.is_alive()) e.destruct();
    }
    proxies_.clear();
    proxyTris_.clear();
    proxyTriangles_ = 0;
    hlodPending_.clear();
    if (assets_) assets_->dropGenerated("#hlod/");
}

void Streaming::updateHlod(World& world) {
    if (!assets_) return;
    float cs = settings_.cellSize;
    HlodInputs want{terrain_.get(), scatterRules_, cs, filesRevision_};
    auto ready = [](auto& f) { return f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };

    // Phase 2 done: queue the proxies; they are installed a few per frame (GPU buffers only: the meshes were
    // prepared on the worker), each replacing the old proxy of its cell.
    if (ready(hlodMerge_)) {
        hlodPending_ = hlodMerge_.get();
        hlodKeep_.clear();
        for (const HlodResult& r : hlodPending_) hlodKeep_.insert(r.key);
    }
    if (!hlodPending_.empty() || !hlodKeep_.empty()) {
        double deadline = nowMs() + std::max(0.5f, settings_.budgetMs * 0.5f);
        while (!hlodPending_.empty() && nowMs() < deadline) {
            HlodResult r = std::move(hlodPending_.back());
            hlodPending_.pop_back();
            std::string name = std::format("#hlod/{}_{}", r.key.first, r.key.second);
            if (auto it = proxies_.find(r.key); it != proxies_.end()) {
                flecs::entity old(world.ecs(), it->second);
                if (old.is_alive()) old.destruct();
                proxyTriangles_ -= proxyTris_[r.key];
            }
            assets_->setGenerated(name, *r.model, &r.materials);
            flecs::entity e = world.ecs().entity();
            e.set<Transform>({{r.key.first * cs, 0, r.key.second * cs}, quat{}, {1, 1, 1}});
            e.set<ModelRef>({name});
            e.set<HlodProxy>({r.key.first, r.key.second});
            proxies_[r.key] = e.id();
            proxyTris_[r.key] = r.triangles;
            proxyTriangles_ += r.triangles;
        }
        if (hlodPending_.empty()) { // all installed: drop proxies of cells that no longer have content
            for (auto it = proxies_.begin(); it != proxies_.end();) {
                if (hlodKeep_.count(it->first)) { ++it; continue; }
                flecs::entity old(world.ecs(), it->second);
                if (old.is_alive()) old.destruct();
                proxyTriangles_ -= proxyTris_[it->first];
                proxyTris_.erase(it->first);
                it = proxies_.erase(it);
            }
            hlodKeep_.clear();
        }
    }

    // Phase 1 done: look up model geometry on the main thread (loading models if needed), then merge on a worker.
    if (ready(hlodGather_)) {
        std::vector<HlodCell> cells = hlodGather_.get();
        std::map<std::string, HlodSource> sources;
        for (const HlodCell& c : cells)
            for (const HlodItem& it : c.items) {
                if (sources.count(it.model)) continue;
                if (it.isBuilding && !assets_->hasModel(it.model)) assets_->setGenerated(it.model, buildBuildingMesh(it.building));
                const Model* m = assets_->model(it.model);
                HlodSource src;
                if (m && m->error.empty() && m->proxyGeometry) {
                    src.geometry = m->proxyGeometry;
                    src.materials = m->materials;
                    src.radius = length(m->boundsMax - m->boundsMin) * 0.5f;
                    src.simplify = !it.isBuilding;
                }
                sources[it.model] = std::move(src);
            }
        hlodMerge_ = std::async(std::launch::async, [cells = std::move(cells), sources = std::move(sources), cs] {
            std::vector<HlodResult> out;
            for (const HlodCell& c : cells) {
                float3 origin{c.key.first * cs, 0, c.key.second * cs};
                ModelData md;
                std::vector<GpuMaterial> mats;
                std::vector<char> simplify;
                std::map<std::pair<std::string, uint32_t>, size_t> partOf;
                for (const HlodItem& it : c.items) {
                    auto s = sources.find(it.model);
                    if (s == sources.end() || !s->second.geometry) continue;
                    const HlodSource& src = s->second;
                    if (src.simplify && src.radius * it.scale < 2.5f) continue; // bushes, rocks, props: invisible at proxy range
                    float4x4 nm = transpose(inverse(it.xform));
                    for (const PartData& pd : *src.geometry) {
                        auto key = std::pair{it.model, pd.material};
                        auto [pi, fresh] = partOf.try_emplace(key, md.parts.size());
                        if (fresh) {
                            md.parts.push_back({});
                            md.parts.back().material = (uint32_t)mats.size();
                            GpuMaterial gm = src.materials.empty() ? GpuMaterial{}
                                                                   : src.materials[std::min<size_t>(pd.material, src.materials.size() - 1)];
                            mats.push_back(gm);
                            md.materials.push_back(gm.params);
                            simplify.push_back(src.simplify);
                        }
                        PartData& dst = md.parts[pi->second];
                        uint32_t base = (uint32_t)dst.vertices.size();
                        for (const Vertex& v : pd.vertices) {
                            Vertex o = v;
                            float3 p = it.xform.transformPoint({v.pos[0], v.pos[1], v.pos[2]}) - origin;
                            float3 n = normalize(nm.transformDir({v.normal[0], v.normal[1], v.normal[2]}));
                            o.pos[0] = p.x, o.pos[1] = p.y, o.pos[2] = p.z;
                            o.normal[0] = n.x, o.normal[1] = n.y, o.normal[2] = n.z;
                            dst.vertices.push_back(o);
                        }
                        for (uint32_t i : pd.indices) dst.indices.push_back(base + i);
                    }
                }
                if (md.parts.empty()) continue;
                uint64_t tris = 0;
                for (size_t i = 0; i < md.parts.size(); ++i) {
                    PartData& p = md.parts[i];
                    if (simplify[i] && p.indices.size() > 600) {
                        std::vector<uint32_t> outIdx(p.indices.size());
                        size_t target = p.indices.size() / 12 / 3 * 3; // ~15 px trees at 600 m: a silhouette is enough
                        size_t n = meshopt_simplifySloppy(outIdx.data(), p.indices.data(), p.indices.size(), p.vertices[0].pos,
                                                          p.vertices.size(), sizeof(Vertex), target, 0.02f);
                        if (n >= 3) {
                            outIdx.resize(n);
                            p.indices.swap(outIdx);
                        }
                    }
                    tris += p.indices.size() / 3;
                    md.nodes.push_back({(uint32_t)i, float4x4{}});
                }
                out.push_back({c.key, Assets::prepare(std::move(md), /*cpuCopies=*/false), std::move(mats), tris});
            }
            return out;
        });
    }

    // Inputs changed and nothing in flight: start gathering every cell of the world (terrain area + cell files).
    if (!settings_.hlod && !proxies_.empty()) clearProxies(world);
    if (settings_.hlod && !hlodGather_.valid() && !hlodMerge_.valid() && hlodPending_.empty() &&
        !(hlodBuilt_ && *hlodBuilt_ == want)) {
        hlodBuilt_ = want;
        std::set<CellKey> keys(files_.begin(), files_.end());
        if (terrain_ && !scatterRules_.empty()) {
            const TerrainData& t = *terrain_;
            float ext = t.desc.spacing * (t.n - 1);
            CellKey a = cellAt(t.origin.x + 0.01f, t.origin.y + 0.01f), b = cellAt(t.origin.x + ext - 0.01f, t.origin.y + ext - 0.01f);
            for (int cz = a.second; cz <= b.second; ++cz)
                for (int cx = a.first; cx <= b.first; ++cx) keys.insert({cx, cz});
        }
        std::set<CellKey> files = files_;
        auto terrain = terrain_;
        auto rules = scatterRules_;
        fs::path dir = cellDir_;
        hlodGather_ = std::async(std::launch::async, [=]() {
            std::vector<HlodCell> out;
            World scratch; // file entities are parsed with the real props code (ground snapping included)
            scratch.terrain = terrain;
            for (CellKey k : keys) {
                bool hasFile = files.count(k) > 0;
                LoadResult r = loadCell(k, hasFile, dir / std::format("{}_{}.json", k.first, k.second), cs, terrain, rules);
                HlodCell c{k, {}};
                for (const ScatterInstance& si : r.scatter)
                    if (si.rule < rules.size())
                        c.items.push_back({rules[si.rule].model, {}, false, trs(si.pos, si.rot, {si.scale, si.scale, si.scale}), si.scale});
                for (auto it = r.entities.begin(); it != r.entities.end(); ++it) {
                    flecs::entity e = scratch.ecs().entity();
                    if (applyProps(scratch, e, json(it.value())).empty()) {
                        const Transform* t = e.try_get<Transform>();
                        float4x4 m = t ? t->matrix() : float4x4{};
                        float sc = t ? std::max({t->scale.x, t->scale.y, t->scale.z}) : 1.f;
                        if (const Building* b = e.try_get<Building>())
                            c.items.push_back({b->desc.modelName(), b->desc, true, m, sc});
                        else if (const ModelRef* mr = e.try_get<ModelRef>(); mr && !e.has<Primitive>())
                            c.items.push_back({mr->path, {}, false, m, sc});
                    }
                    e.destruct();
                }
                if (!c.items.empty()) out.push_back(std::move(c));
            }
            return out;
        });
    }

    // A proxy shows while its cell is not fully loaded.
    for (auto& [k, id] : proxies_) {
        flecs::entity e(world.ecs(), id);
        if (!e.is_alive()) continue;
        auto it = cells_.find(k);
        bool loaded = it != cells_.end() && it->second.state == Cell::Loaded;
        if (loaded && !e.has<Hidden>()) e.add<Hidden>();
        else if (!loaded && e.has<Hidden>()) e.remove<Hidden>();
    }
}

StreamingStats Streaming::stats() const {
    StreamingStats s;
    for (auto& [_, c] : cells_) {
        if (c.state == Cell::Loaded) s.loaded++;
        else s.loading++;
        s.fileEntities += (uint32_t)c.names.size();
        s.scatterEntities += (uint32_t)(c.entities.size() - c.names.size());
    }
    s.files = (uint32_t)files_.size();
    s.proxies = (uint32_t)proxies_.size();
    s.proxyTriangles = proxyTriangles_;
    s.hlodBuilding = hlodGather_.valid() || hlodMerge_.valid() || !hlodPending_.empty();
    s.lastApplyMs = lastApplyMs_;
    for (auto& [_, ms] : applyHistory_) s.worstApplyMs = std::max(s.worstApplyMs, ms);
    return s;
}

std::string Streaming::status(const World& world) const {
    if (!active(world)) return "off";
    StreamingStats s = stats();
    std::string hlod = !settings_.hlod ? "hlod off"
                       : std::format("hlod {} proxies ({:.0f}k tris){}", s.proxies, s.proxyTriangles / 1000.0,
                                     s.hlodBuilding ? ", building" : "");
    return std::format("{} cells loaded{} ({:g} m cells, {:g} m radius, {} files) | {} file entities, {} scatter | "
                       "apply {:.2f} ms (worst {:.1f} ms in 10 s) | {}",
                       s.loaded, s.loading ? std::format(", {} loading", s.loading) : "", settings_.cellSize,
                       settings_.radius, s.files, s.fileEntities, s.scatterEntities, s.lastApplyMs, s.worstApplyMs, hlod);
}

} // namespace kairn
