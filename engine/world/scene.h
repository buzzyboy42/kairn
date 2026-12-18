#pragma once
// Scene files: { "env": {...}, "entities": { "<name>": {props}, ... } }  (see docs/scene.md)
// Reloads are incremental: only entities whose JSON changed are re-applied, and entities
// removed from the file are destroyed. Entities spawned by scripts are never touched.
#include <filesystem>
#include <string>
#include <unordered_map>

namespace kairn {

class World;

class SceneFile {
public:
    bool load(World& world, const std::filesystem::path& file, const std::string& displayName);
    const std::string& status() const { return status_; }
    const std::filesystem::path& path() const { return path_; }
    void forget() { // the next load re-applies everything
        applied_.clear();
        envApplied_.clear();
        terrainApplied_.clear();
        streamingApplied_.clear();
        roadsApplied_.clear();
    }

private:
    std::filesystem::path path_;
    std::unordered_map<std::string, std::string> applied_; // entity name → JSON last applied
    std::string envApplied_;
    std::string terrainApplied_;
    std::string streamingApplied_;
    std::string roadsApplied_;
    std::string status_ = "no scene loaded";
};

} // namespace kairn
