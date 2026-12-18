#pragma once
// Tileable 3D noise volumes for clouds and fog (cloud_noise.cpp).
#include <cstdint>
#include <vector>

namespace kairn {

struct CloudNoise {
    static constexpr int kShape = 64, kDetail = 32;
    std::vector<uint8_t> shape;  // kShape^3 RGBA8
    std::vector<uint8_t> detail; // kDetail^3 RGBA8
};

CloudNoise generateCloudNoise(); // ~0.1 s on the job system

} // namespace kairn
