#pragma once
// Asset manager. M1a loads models synchronously on first use (with parallel mesh processing
// and image decoding); M3 moves this to async streaming with a cooked on-disk format.
#include "assets/model.h"
#include "assets/texture_stream.h"
#include "world/world.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>

namespace kairn {

struct PreparedModel; // CPU-processed model data, ready for GPU upload

class Assets {
public:
    Assets(rhi::Device* device, std::filesystem::path projectDir);
    ~Assets();

    // Model at a project-relative path (.glb, .gltf, .fbx, .obj). Never null: on failure the model has
    // `error` set and no geometry, and it is retried when its files change.
    const Model* model(const std::string& relPath);
    // Bumped whenever a model is loaded, reloaded or dropped (invalidates cached Model pointers).
    uint64_t generation() const { return generation_; }
    const Model* primitive(PrimitiveKind kind) const { return primitives_[(int)kind].get(); }
    // Generated geometry (roads, buildings, HLOD proxies) registered under a name starting with '#'. Replaces a
    // model of the same name. `external` materials use textures owned by other models (not released here).
    const Model* setGenerated(const std::string& name, ModelData&& data,
                              const std::vector<GpuMaterial>* materials = nullptr);
    // CPU half of an upload (mesh optimization, LODs, image decoding): safe on any thread. Then setGenerated on the
    // main thread only creates the GPU buffers.
    static std::shared_ptr<PreparedModel> prepare(ModelData&& data, bool cpuCopies = true);
    const Model* setGenerated(const std::string& name, PreparedModel& prepared,
                              const std::vector<GpuMaterial>* materials = nullptr);
    bool hasModel(const std::string& name) const { return models_.count(name) != 0; }
    void dropGenerated(const std::string& prefix); // e.g. "#road/" before regenerating all roads

    // Reload models affected by a changed file. Returns true if any reloaded.
    bool onFileChanged(const std::filesystem::path& file);
    static bool isAssetFile(const std::filesystem::path& file);

    TextureStreamer& textureStreamer() { return *streamer_; }
    const TextureStreamer& textureStreamer() const { return *streamer_; }

    rhi::TextureHandle white() const { return white_; }
    rhi::TextureHandle flatNormal() const { return flatNormal_; }
    rhi::SamplerHandle sampler() const { return sampler_; }

    // e.g. "2 models (1 failed: assets/car.fbx), 6 textures, 48.2 MB"
    std::string summary() const;
    std::vector<const Model*> models() const;

private:
    uint64_t generation_ = 1;
    struct Entry {
        std::filesystem::path source;
        std::unique_ptr<Model> model;
    };
    std::unique_ptr<Model> load(const std::filesystem::path& abs, const std::string& rel);
    static std::filesystem::path cookedPath(const std::string& rel);
    uint32_t cookedLoads_ = 0, cookedWrites_ = 0;
    std::unique_ptr<Model> upload(ModelData&& data, const std::string& name);
    std::unique_ptr<Model> finish(PreparedModel& prepared, const std::string& name);
    void release(Model& m);

    rhi::Device* device_;
    std::unique_ptr<TextureStreamer> streamer_;
    std::filesystem::path projectDir_;
    std::unordered_map<std::string, Entry> models_;
    std::unique_ptr<Model> primitives_[3];
    rhi::TextureHandle white_, flatNormal_;
    rhi::SamplerHandle sampler_;
};

} // namespace kairn
