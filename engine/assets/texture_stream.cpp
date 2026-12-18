#include "assets/texture_stream.h"

#include "assets/textures.h"
#include "core/log.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>

namespace fs = std::filesystem;

namespace kairn {

namespace {
// Seconds a texture keeps its detail after it was last seen (looking away and back costs nothing).
constexpr double kKeep = 3.0;
// Up to this much read from disk at once.
constexpr int kMaxLoads = 4;
// Load a level a little before the screen needs it (log2 units): hides the swap at walking and driving speed.
constexpr float kPrefetch = 0.6f;
} // namespace

TextureStreamer::~TextureStreamer() {
    for (auto& t : texs_)
        if (t.pending.valid()) t.pending.wait();
}

uint32_t TextureStreamer::newSlot() {
    slotPx_.push_back(0.f);
    return nextSlot_++;
}

rhi::TextureHandle TextureStreamer::add(ReadyImage& img, uint32_t slot, const char* label) {
    if (img.file.empty() || img.offsets.size() != img.levels.size() || img.levels.empty()) return {};
    Tex t;
    t.slot = slot;
    t.file = img.file;
    t.offsets = img.offsets;
    t.sizes = img.sizes;
    t.w = img.w;
    t.h = img.h;
    t.levels = (uint32_t)img.levels.size();
    t.format = img.format;
    t.floor = 0;
    while (t.floor + 1 < t.levels && std::max(t.w >> t.floor, t.h >> t.floor) > kStreamFloor) ++t.floor;
    t.resident = t.want = t.need = t.floor;
    for (uint32_t l = t.floor; l < t.levels; ++l)
        if (img.levels[l].size() != t.sizes[l]) return {}; // (not read: can't start from it)
    t.handle = device_->createTexture({.width = std::max(1u, t.w >> t.floor), .height = std::max(1u, t.h >> t.floor),
                                       .format = t.format, .mipLevels = t.levels - t.floor, .label = label});
    if (!t.handle) return {};
    for (uint32_t l = t.floor; l < t.levels; ++l)
        device_->uploadTextureLevel(t.handle, l - t.floor, img.levels[l].data(), img.levels[l].size());
    rhi::TextureHandle h = t.handle;
    texs_.push_back(std::move(t));
    return h;
}

void TextureStreamer::forget(rhi::TextureHandle h) {
    for (auto& t : texs_)
        if (t.handle.id == h.id) t.dead = true; // removed in update (after any read in flight finishes)
}

void TextureStreamer::demand(const std::vector<std::pair<uint32_t, float>>& slotPx) {
    for (auto& [slot, px] : slotPx)
        if (slot < slotPx_.size()) slotPx_[slot] = std::max(slotPx_[slot], px);
}

uint64_t TextureStreamer::bytesFrom(const Tex& t, uint32_t top) const {
    uint64_t n = 0;
    for (uint32_t l = top; l < t.levels; ++l) n += t.sizes[l];
    return n;
}

uint64_t TextureStreamer::residentBytes() const {
    uint64_t n = 0;
    for (auto& t : texs_)
        if (!t.dead) n += bytesFrom(t, t.resident);
    return n;
}

void TextureStreamer::rebuild(Tex& t, uint32_t top, Loaded* fresh) {
    rhi::TextureHandle n = device_->createTexture({.width = std::max(1u, t.w >> top), .height = std::max(1u, t.h >> top),
                                                   .format = t.format, .mipLevels = t.levels - top,
                                                   .label = "streamed texture"});
    if (!n) return;
    for (uint32_t l = top; l < t.levels; ++l) {
        if (l < t.resident) { // new detail from disk
            const auto& d = fresh->levels[l - fresh->top];
            device_->uploadTextureLevel(n, l - top, d.data(), d.size());
        } else {              // already on the GPU
            device_->copyTextureLevel(t.handle, l - t.resident, n, l - top);
        }
    }
    device_->swapTextures(t.handle, n); // the handle everyone holds now has the new texture
    device_->destroyTexture(n);         // (the old one; in-flight GPU work keeps it alive until done)
    t.resident = top;
}

void TextureStreamer::update(double now) {
    // Drop forgotten textures once nothing is reading for them.
    texs_.erase(std::remove_if(texs_.begin(), texs_.end(),
                               [](Tex& t) { return t.dead && (!t.pending.valid() || t.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready); }),
                texs_.end());

    // What each texture needs: mip m has (w >> m) texels per UV unit; the screen shows `px` pixels per UV unit.
    behindNow_ = 0;
    for (auto& t : texs_) {
        if (t.dead) continue;
        float px = t.slot < slotPx_.size() ? slotPx_[t.slot] : 0.f;
        if (px > 0) {
            t.px = px;
            t.seen = now;
        } else if (now - t.seen > kKeep) {
            t.px = 0;
        }
        float w = (float)std::max(t.w, t.h);
        auto levelFor = [&](float bias) -> uint32_t {
            if (t.px <= 0) return t.floor;
            float m = std::log2(w / t.px) - bias;
            return (uint32_t)std::clamp((int)std::floor(m), 0, (int)t.floor);
        };
        t.need = levelFor(0.f);
        t.want = levelFor(kPrefetch);
        if (px > 0 && t.resident > t.need) ++behindNow_;
    }
    behindFrames_ += behindNow_;
    std::fill(slotPx_.begin(), slotPx_.end(), 0.f);

    // Fit the budget: drop a level from whichever texture loses least (most texels per screen pixel) until it fits.
    uint64_t total = 0;
    for (auto& t : texs_)
        if (!t.dead) total += bytesFrom(t, t.want);
    while (total > budget_) {
        Tex* best = nullptr;
        float bestRatio = 1e30f;
        for (auto& t : texs_) {
            if (t.dead || t.want >= t.floor) continue;
            float texels = (float)(std::max(t.w, t.h) >> t.want);
            float ratio = t.px > 0 ? t.px / texels : 0.f; // screen pixels per texel at the wanted level
            if (ratio < bestRatio) bestRatio = ratio, best = &t;
        }
        if (!best) break;
        total -= best->sizes[best->want];
        ++best->want;
    }

    int loading = 0;
    for (auto& t : texs_) loading += t.loading ? 1 : 0;
    // Finish reads, shrink what is over, start reads for what is under (the neediest first).
    std::vector<Tex*> grow;
    for (auto& t : texs_) {
        if (t.dead) continue;
        if (t.loading && t.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            Loaded l = t.pending.get();
            t.loading = false;
            --loading;
            if (l.ok && l.top < t.resident) {
                uint32_t top = std::max(l.top, t.want); // (it may want less by now)
                if (top < t.resident) rebuild(t, top, &l);
            } else if (!l.ok) {
                log::warn("assets", "texture streaming: cannot read {}", t.file.string());
            }
        }
        if (t.loading) continue;
        if (t.want > t.resident) rebuild(t, t.want, nullptr);
        else if (t.want < t.resident) grow.push_back(&t);
    }
    std::sort(grow.begin(), grow.end(), [](Tex* a, Tex* b) { return a->px * (1 << a->want) > b->px * (1 << b->want); });
    for (Tex* t : grow) {
        if (loading >= kMaxLoads) break;
        uint32_t top = t->want, end = t->resident;
        fs::path file = t->file;
        std::vector<uint64_t> off(t->offsets.begin() + top, t->offsets.begin() + end),
                              size(t->sizes.begin() + top, t->sizes.begin() + end);
        t->pending = std::async(std::launch::async, [file, off, size, top] {
            Loaded l;
            l.top = top;
            std::ifstream in(file, std::ios::binary);
            if (!in) return l;
            for (size_t i = 0; i < off.size(); ++i) {
                l.levels.emplace_back(size[i]);
                in.seekg((std::streamoff)off[i]);
                if (!in.read((char*)l.levels.back().data(), (std::streamsize)size[i])) return l;
            }
            l.ok = true;
            return l;
        });
        t->loading = true;
        ++loading;
    }
}

std::string TextureStreamer::status() const {
    size_t n = 0;
    int loading = 0;
    for (auto& t : texs_)
        if (!t.dead) ++n, loading += t.loading ? 1 : 0;
    return std::format("{} streamed, {:.1f} of {:.0f} MB, {} loading, {} behind", n, residentBytes() / 1048576.0,
                       budget_ / 1048576.0, loading, behindNow_);
}

std::vector<TextureStreamer::Info> TextureStreamer::info() const {
    std::vector<Info> out;
    for (auto& t : texs_)
        if (!t.dead) out.push_back({t.resident, t.want, t.need, t.levels, t.w, t.h, bytesFrom(t, t.resident)});
    return out;
}

} // namespace kairn
