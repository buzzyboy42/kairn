#pragma once
// One frame of game UI geometry, as engine/ui records it from RmlUi and the renderer draws it
// (render/game_ui_draw.cpp). Plain data: neither side's library leaks into the other.
#include <array>
#include <cstdint>
#include <vector>

namespace kairn {

struct UiVertex {          // matches Rml::Vertex: 20 bytes
    float x, y;            // context pixels
    uint32_t color;        // RGBA8, premultiplied alpha
    float u, v;
};

struct UiGradient {
    int func = 0;          // 0 linear, 1 radial, 2 conic, 3-5 their repeating forms
    int stops = 0;         // up to 16
    float p[2] = {}, v[2] = {}; // linear: start, end - start; radial: center, 1 / radius; conic: center, (cos, sin)
    float pos[16] = {};
    float color[16][4] = {}; // premultiplied RGBA
};

struct UiDraw {
    uint32_t firstIndex = 0, indexCount = 0, firstVertex = 0;
    uint32_t texture = 0;  // a renderer UI texture id; 0 = none (white)
    float translate[2] = {};
    int scissor[4] = {};   // x, y, w, h in context pixels
    bool scissorOn = false;
    int transform = -1;    // index into transforms, -1 = none
    int gradient = -1;     // index into gradients, -1 = none
};

struct UiFrame {
    uint32_t width = 0, height = 0; // context size in pixels; the draw scales it to the target
    std::vector<UiVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<UiDraw> draws;
    std::vector<std::array<float, 16>> transforms; // column-major 4x4, context pixels -> context pixels
    std::vector<UiGradient> gradients;
    bool empty() const { return draws.empty(); }
};

} // namespace kairn
