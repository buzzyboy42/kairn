#pragma once
// World streaming: the world is a grid of square cells. Each cell can have a file (world/cells/<cx>_<cz>.json, same
// "entities" format as the scene file) and terrain scatter (generated from terrain.scatter rules). Cells near the
// camera load on worker threads (file read + JSON parse + scatter placement) and are applied on the main thread
// within a per-frame time budget, so loading never stalls a frame; far cells unload.
#include "assets/building.h"
#include "assets/model.h"
#include "core/math.h"
#include "terrain/terrain.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace kairn {

class World;
class Assets;
struct PreparedModel;

struct StreamingSettings {
    float cellSize = 256;   // meters
    float radius = 600;     // cells closer than this to the camera are loaded
    float budgetMs = 2;     // main-thread time per frame for creating/destroying cell entities
    bool hlod = true;       // far cells show a merged, simplified proxy (HLOD) until they load
    bool operator==(const StreamingSettings&) const = default;
};

struct StreamingStats {
    uint32_t loaded = 0, loading = 0, files = 0;
    uint32_t fileEntities = 0, scatterEntities = 0;
    double lastApplyMs = 0, worstApplyMs = 0; // main-thread cost (last frame, worst in the last 10 s)
    uint32_t proxies = 0, proxiesShown = 0;
    uint64_t proxyTriangles = 0;
    bool hlodBuilding = false;
};

class Streaming {
public:
    using CellKey = std::pair<int, int>;

    void setProject(const std::filesystem::path& projectDir); // scans world/cells
    void setAssets(Assets* assets) { assets_ = assets; }       // HLOD proxies need model geometry
    // Call every frame (also while paused). `wait` loads and applies everything needed right now (play reset).
    void update(World& world, float3 focus, bool wait = false);
    // Entities were destroyed elsewhere (game reset): forget all cells; they reload on the next update.
    void forget();
    void onFileChanged(const std::filesystem::path& p); // a cell file was written / created / deleted

    bool active(const World& world) const;              // streaming settings present, or terrain scatter
    CellKey cellAt(float x, float z) const;
    std::filesystem::path cellFile(CellKey c) const;     // absolute path (the file may not exist)
    std::string cellName(CellKey c) const;               // "world/cells/3_-2.json"
    std::string status(const World& world) const;
    StreamingStats stats() const;
    // Cell file a world-space entity name came from, if it is loaded from one.
    std::optional<CellKey> cellOf(const std::string& entityName) const;

private:
    struct ScatterInstance {
        uint16_t rule;
        float3 pos;
        quat rot;
        float scale;
    };
    struct LoadResult {
        nlohmann::ordered_json entities;
        std::vector<ScatterInstance> scatter;
        std::string error;
    };
    struct Cell {
        enum State { Loading, Applying, Loaded } state = Loading;
        std::future<LoadResult> job;
        LoadResult data;
        size_t nextFile = 0, nextScatter = 0;
        std::vector<uint64_t> entities;   // created by this cell
        std::vector<std::string> names;   // file entity names
        bool stale = false;               // file changed while loading/loaded: reload
    };

    std::filesystem::path projectDir_, cellDir_;
    std::set<CellKey> files_;
    std::map<CellKey, Cell> cells_;
    std::map<std::string, CellKey> nameToCell_;
    StreamingSettings settings_;
    std::shared_ptr<const TerrainData> terrain_;       // what the loaded scatter was placed on
    std::vector<ScatterRule> scatterRules_;             // what the loaded scatter was generated from
    double lastApplyMs_ = 0;
    std::vector<std::pair<double, double>> applyHistory_; // (time, ms) of expensive frames

    void unload(World& world, CellKey key, Cell& c);
    bool applySome(World& world, CellKey key, Cell& c, double deadline);
    static LoadResult loadCell(CellKey k, bool hasFile, const std::filesystem::path& file, float cellSize,
                               std::shared_ptr<const TerrainData> terrain, const std::vector<ScatterRule>& rules);

    // HLOD: one proxy model per cell (scatter, models and buildings merged; trees simplified). Built in two worker
    // phases: gather (placement, file parsing) and merge (after the main thread provides model geometry).
    struct HlodItem {
        std::string model;         // project path, or a building's generated name
        BuildingDesc building;     // when isBuilding
        bool isBuilding = false;
        float4x4 xform;            // world
        float scale = 1;
    };
    struct HlodCell {
        CellKey key;
        std::vector<HlodItem> items;
    };
    struct HlodSource {
        std::shared_ptr<const std::vector<PartData>> geometry;
        std::vector<GpuMaterial> materials;
        float radius = 0;
        bool simplify = true; // trees and props: aggressive; buildings: kept exact
    };
    struct HlodResult {
        CellKey key;
        std::shared_ptr<PreparedModel> model;
        std::vector<GpuMaterial> materials;
        uint64_t triangles = 0;
    };
    struct HlodInputs {
        const TerrainData* terrain = nullptr;
        std::vector<ScatterRule> rules;
        float cellSize = 0;
        uint64_t files = 0;
        bool operator==(const HlodInputs&) const = default;
    };
    std::future<std::vector<HlodCell>> hlodGather_;
    std::future<std::vector<HlodResult>> hlodMerge_;
    std::optional<HlodInputs> hlodBuilt_;  // inputs of the proxies shown (or being built)
    std::map<CellKey, uint64_t> proxies_;  // cell -> proxy entity
    std::map<CellKey, uint64_t> proxyTris_;
    std::vector<HlodResult> hlodPending_;  // built, waiting to be installed (a few per frame)
    std::set<CellKey> hlodKeep_;           // cells in the newest build (others are removed once installed)
    uint64_t proxyTriangles_ = 0;
    uint64_t filesRevision_ = 0;
    Assets* assets_ = nullptr;
    void updateHlod(World& world);
    void clearProxies(World& world);
};

} // namespace kairn
