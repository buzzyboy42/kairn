#pragma once
// Model textures made ready for the GPU: decoded, a full mip chain built on the CPU (in linear light for colour,
// renormalised for normal maps) and, where the GPU can sample them, block-compressed (BC1/BC3 colour, BC4 single
// channel, BC5 normal maps). The result is what the cook cache stores (docs/shipping.md).
#include "assets/model.h"

#include <filesystem>
#include <string>
#include <vector>

namespace kairn {

enum class TexUse : uint8_t {
    Color, // base colour, emissive: BC1 (BC3 with alpha)
    Data,  // metal/rough, occlusion: BC1 unorm
    Normal // tangent-space normal map: BC5 (XY; the shader rebuilds Z)
};

struct ReadyImage {
    uint32_t w = 0, h = 0;
    rhi::Format format = rhi::Format::RGBA8_UNORM;
    std::vector<std::vector<uint8_t>> levels; // mip 0 first
    float3 mean{1, 1, 1};                     // linear mean colour of mip 0 (GI bounce colour)
    std::string error;                        // decode failed: no levels
    // Read from a cooked file: where each level is in it. Large levels are then left empty (streamed in later).
    std::filesystem::path file;
    std::vector<uint64_t> offsets, sizes;
    uint64_t bytes() const {
        uint64_t n = 0;
        for (auto& l : levels) n += l.size();
        return n;
    }
};

// Decodes `src` (stb_image) and builds the mips; `compress` picks BC formats (else RGBA8 levels).
ReadyImage buildImage(const ImageSource& src, TexUse use, bool compress);

} // namespace kairn
