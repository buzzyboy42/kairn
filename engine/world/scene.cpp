#include "world/scene.h"

#include "core/log.h"
#include "world/props.h"

#include <fstream>
#include <sstream>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace kairn {

bool SceneFile::load(World& world, const fs::path& file, const std::string& name) {
    path_ = file;
    std::ifstream in(file);
    if (!in) {
        status_ = name + ": file not found";
        log::write(log::Level::Error, "scene", "cannot open scene file", name);
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();

    json doc;
    try {
        doc = json::parse(ss.str(), nullptr, true, /*ignore_comments=*/true);
    } catch (const json::parse_error& e) {
        std::string msg = e.what();
        if (auto p = msg.find("] "); p != std::string::npos) msg = msg.substr(p + 2); // drop "[json.exception...]"
        log::write(log::Level::Error, "scene", "invalid JSON, scene not reloaded: " + msg, name);
        status_ = name + ": JSON error (see logs)";
        return false;
    }
    if (!doc.is_object()) {
        log::write(log::Level::Error, "scene", "top level must be an object with \"env\" and \"entities\"", name);
        status_ = name + ": invalid";
        return false;
    }
    for (auto& [k, _] : doc.items())
        if (k != "env" && k != "entities" && k != "terrain" && k != "streaming" && k != "roads")
            log::write(log::Level::Warn, "scene",
                       "unknown top-level key '" + k + "' ignored (valid: env, terrain, roads, streaming, entities)", name);

    int errors = 0, changed = 0, removed = 0;

    // Environment.
    if (doc.contains("env")) {
        std::string dump = doc["env"].dump();
        if (dump != envApplied_) {
            Environment fresh;
            std::string err = applyEnv(fresh, doc["env"]); // unspecified fields fall back to defaults
            if (err.empty()) {
                world.env = fresh;
                envApplied_ = dump;
                ++changed;
            } else {
                log::write(log::Level::Error, "scene", "env: " + err, name);
                ++errors;
            }
        }
    }

    // Terrain (built asynchronously by the engine when the settings change).
    {
        std::string dump = doc.contains("terrain") ? doc["terrain"].dump() : "null";
        if (dump != terrainApplied_) {
            if (dump == "null") {
                world.terrainDesc.reset();
                terrainApplied_ = dump;
                ++changed;
            } else {
                TerrainDesc fresh;
                std::string err = applyTerrain(fresh, doc["terrain"]);
                if (err.empty()) {
                    world.terrainDesc = fresh;
                    terrainApplied_ = dump;
                    ++changed;
                } else {
                    log::write(log::Level::Error, "scene", "terrain: " + err, name);
                    ++errors;
                }
            }
        }
    }

    // Streaming (cell size, load radius).
    {
        std::string dump = doc.contains("streaming") ? doc["streaming"].dump() : "null";
        if (dump != streamingApplied_) {
            if (dump == "null") {
                world.streaming.reset();
                streamingApplied_ = dump;
            } else {
                StreamingSettings fresh;
                std::string err = applyStreaming(fresh, doc["streaming"]);
                if (err.empty()) {
                    world.streaming = fresh;
                    streamingApplied_ = dump;
                    ++changed;
                } else {
                    log::write(log::Level::Error, "scene", "streaming: " + err, name);
                    ++errors;
                }
            }
        }
    }

    // Roads (built with the terrain by the engine).
    {
        std::string dump = doc.contains("roads") ? doc["roads"].dump() : "null";
        if (dump != roadsApplied_) {
            std::vector<RoadDesc> fresh;
            std::string err = dump == "null" ? "" : applyRoads(fresh, doc["roads"]);
            if (err.empty()) {
                world.roads = std::move(fresh);
                roadsApplied_ = dump;
                ++changed;
            } else {
                log::write(log::Level::Error, "scene", err, name);
                ++errors;
            }
        }
    }

    // Entities.
    const json empty = json::object();
    const json& ents = doc.contains("entities") ? doc["entities"] : empty;
    if (!ents.is_object()) {
        log::write(log::Level::Error, "scene", "\"entities\" must be an object keyed by entity name", name);
        status_ = name + ": invalid";
        return false;
    }
    for (auto& [ename, props] : ents.items()) {
        std::string dump = props.dump();
        auto it = applied_.find(ename);
        if (it != applied_.end() && it->second == dump && world.find(ename)) continue; // unchanged
        flecs::entity e = world.spawn(ename);
        resetProps(e); // the file is the whole truth for this entity
        std::string err = applyProps(world, e, props);
        if (!err.empty()) {
            log::write(log::Level::Error, "scene", "entity '" + ename + "': " + err, name);
            ++errors;
            applied_.erase(ename);
            continue;
        }
        e.add<SceneOwned>();
        applied_[ename] = dump;
        ++changed;
    }
    for (auto it = applied_.begin(); it != applied_.end();) {
        if (!ents.contains(it->first)) {
            flecs::entity e = world.find(it->first);
            if (e && e.has<SceneOwned>()) e.destruct();
            it = applied_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }

    status_ = name + (errors ? ": " + std::to_string(errors) + " error(s)" : " ok") + " (" +
              std::to_string(ents.size()) + " entities)";
    if (changed || removed || errors)
        log::info("scene", "{}: {} changed, {} removed, {} error(s)", name, changed, removed, errors);
    return errors == 0;
}

} // namespace kairn
