#pragma once
// "#map": a generated top-down map of the world for game UI documents (docs/ui.md).
#include <cstdint>
#include <vector>

namespace kairn {
class World;
}

namespace kairn::ui {

struct MapInfo {
    float x = 0, z = 0; // world x, z at the image's top-left corner (north-west; -z is up)
    float size = 0;     // meters across (square)
    int pixels = 0;
};

bool mapInfo(World& world, int pixels, MapInfo& info); // false without terrain
bool renderMap(World& world, int pixels, std::vector<uint8_t>& rgba, MapInfo& info);

} // namespace kairn::ui
