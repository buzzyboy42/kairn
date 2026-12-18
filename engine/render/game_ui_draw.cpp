// Game UI draw (engine/ui's RmlUi geometry, recorded as a UiFrame) and the textures it uses.
// The frame is laid out in context pixels; the projection maps it onto whatever target it is drawn to, so `look`
// captures at another size show the same layout.
#include "render/renderer.h"

#include "assets/assets.h"

#include <algorithm>
#include <cstring>

namespace kairn {

namespace {
struct GameUiConstants {
    float m[4][4];      // columns
    float grad[4];
    int32_t info[4];
    float stopPos[16];
    float stopColor[16][4];
};
static_assert(sizeof(UiVertex) == 20, "game_ui.slang reads 5 words per vertex");

void mul(const float a[16], const float b[16], float out[16]) { // column-major a * b
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = s;
        }
}
} // namespace

uint32_t Renderer::createUiTexture(uint32_t w, uint32_t h, const void* rgba) {
    rhi::TextureHandle t = device_->createTexture(
        {.width = w, .height = h, .format = rhi::Format::RGBA8_UNORM, .label = "game ui"});
    if (!t) return 0;
    device_->uploadTexture(t, rgba, (size_t)w * 4);
    gameUiTextures_.push_back(t);
    return t.id;
}

void Renderer::destroyUiTexture(uint32_t id) {
    rhi::TextureHandle t{id};
    auto it = std::find_if(gameUiTextures_.begin(), gameUiTextures_.end(), [&](rhi::TextureHandle x) { return x.id == id; });
    if (it == gameUiTextures_.end()) return;
    gameUiTextures_.erase(it);
    device_->destroyTexture(t);
}

void Renderer::drawGameUi(rhi::CommandList* cmd, const UiFrame& f, rhi::TextureHandle target, uint32_t targetW,
                          uint32_t targetH) {
    if (!gameUiSet_[0] || f.empty() || !f.width || !f.height || !targetW || !targetH) return;
    rhi::RenderPassDesc rp;
    rp.color = target;
    rp.clear = false;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(gameUiSet_[0]);
    cmd->setCullMode(rhi::CullMode::None);
    cmd->setViewport(0, 0, (float)targetW, (float)targetH);
    cmd->setSampler(0, linearClamp_);
    cmd->setData(0, f.vertices.data(), f.vertices.size() * sizeof(UiVertex));
    cmd->setData(1, f.indices.data(), f.indices.size() * sizeof(uint32_t));
    // Context pixels (y down) -> clip space.
    const float proj[16] = {2.f / f.width, 0, 0, 0, 0, -2.f / f.height, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
    float sx = (float)targetW / f.width, sy = (float)targetH / f.height;
    for (const UiDraw& d : f.draws) {
        GameUiConstants c{};
        float model[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, d.translate[0], d.translate[1], 0, 1};
        float m[16];
        if (d.transform >= 0) {
            float tm[16];
            mul(f.transforms[d.transform].data(), model, tm);
            mul(proj, tm, m);
        } else {
            mul(proj, model, m);
        }
        std::memcpy(c.m, m, sizeof m);
        c.info[2] = (int32_t)d.firstVertex;
        c.info[3] = (int32_t)d.firstIndex;
        if (d.gradient >= 0) {
            const UiGradient& g = f.gradients[d.gradient];
            c.info[0] = g.func;
            c.info[1] = std::clamp(g.stops, 1, 16);
            c.grad[0] = g.p[0], c.grad[1] = g.p[1], c.grad[2] = g.v[0], c.grad[3] = g.v[1];
            std::memcpy(c.stopPos, g.pos, sizeof c.stopPos);
            std::memcpy(c.stopColor, g.color, sizeof c.stopColor);
        }
        if (d.scissorOn) {
            int x0 = std::max(0, (int)(d.scissor[0] * sx)), y0 = std::max(0, (int)(d.scissor[1] * sy));
            int x1 = std::min((int)targetW, (int)((d.scissor[0] + d.scissor[2]) * sx + 0.5f));
            int y1 = std::min((int)targetH, (int)((d.scissor[1] + d.scissor[3]) * sy + 0.5f));
            if (x1 <= x0 || y1 <= y0) continue;
            cmd->setScissor(x0, y0, x1 - x0, y1 - y0);
        } else {
            cmd->setScissor(0, 0, 0, 0);
        }
        rhi::TextureHandle tex{d.texture};
        cmd->setTexture(0, tex ? tex : assets_->white());
        cmd->setData(2, &c, sizeof c);
        cmd->draw(d.indexCount);
    }
    cmd->setScissor(0, 0, 0, 0);
    cmd->endRenderPass();
}

} // namespace kairn
