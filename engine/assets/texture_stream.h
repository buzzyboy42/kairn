#pragma once
// Texture streaming (docs/shipping.md): textures of cooked models keep only their small mips on the GPU (up to
// kStreamFloor pixels); larger mips are read from the cooked file when the renderer reports that the texture covers
// enough of the screen, and dropped again when it doesn't, all within a memory budget. A texture keeps its handle
// while it grows and shrinks (a new texture with more or fewer levels is swapped in behind it).
#include "rhi/rhi.h"

#include <filesystem>
#include <future>
#include <string>
#include <vector>

namespace kairn {

constexpr uint32_t kStreamFloor = 128; // levels at most this size (largest side) are always resident

struct ReadyImage;

class TextureStreamer {
public:
    explicit TextureStreamer(rhi::Device* device) : device_(device) {}
    ~TextureStreamer();

    // A new material slot (GpuMaterial::stream) for the textures of one material.
    uint32_t newSlot();
    // Creates the texture from a cooked image (small levels uploaded now) and starts streaming it. Returns 0 when the
    // image has no cooked file to stream from (the caller uploads it whole).
    rhi::TextureHandle add(ReadyImage& img, uint32_t slot, const char* label);
    void forget(rhi::TextureHandle h); // the texture is about to be destroyed (model unloaded or reloaded)

    // Renderer, once a frame: screen pixels per UV unit for each slot seen this frame (largest wins).
    void demand(const std::vector<std::pair<uint32_t, float>>& slotPx);
    // Main thread, once a frame: picks the levels each texture wants, fits them in the budget, finishes reads.
    void update(double now);

    void setBudget(uint64_t bytes) { budget_ = bytes; }
    uint64_t budget() const { return budget_; }
    uint64_t residentBytes() const;
    // "3 streamed, 1.3 of 512 MB, 0 loading, 0 behind"
    std::string status() const;
    // For tests: per texture {resident level, wanted level, needed level, size}.
    struct Info {
        uint32_t resident, want, need, levels, w, h;
        uint64_t bytes;
    };
    std::vector<Info> info() const;
    uint64_t behindFrames() const { return behindFrames_; } // texture-frames shown coarser than needed

private:
    struct Loaded {
        uint32_t top = 0;
        std::vector<std::vector<uint8_t>> levels; // top .. old resident - 1
        bool ok = false;
    };
    struct Tex {
        rhi::TextureHandle handle;
        uint32_t slot = 0;
        std::filesystem::path file;
        std::vector<uint64_t> offsets, sizes;
        uint32_t w = 0, h = 0, levels = 0;
        rhi::Format format{};
        uint32_t floor = 0;    // largest level index always kept (smallest resident top)
        uint32_t resident = 0; // top resident level
        uint32_t want = 0;
        uint32_t need = 0;     // finest level the screen needs (no prefetch bias)
        float px = 0;          // screen pixels per UV unit, last seen
        double seen = -1e9;
        std::future<Loaded> pending;
        bool loading = false;
        bool dead = false;
    };
    uint64_t bytesFrom(const Tex& t, uint32_t top) const;
    void rebuild(Tex& t, uint32_t top, Loaded* fresh); // swap in a texture whose level 0 is `top`

    rhi::Device* device_;
    std::vector<Tex> texs_;
    std::vector<float> slotPx_{0.f};
    uint32_t nextSlot_ = 1;
    uint64_t budget_ = 512ull << 20;
    uint64_t behindFrames_ = 0;
    uint32_t behindNow_ = 0;
};

} // namespace kairn
