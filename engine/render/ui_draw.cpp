// Dear ImGui renderer backend on the RHI: one alpha-blended pass over the display image.
// Textures follow ImGui's ImTextureData protocol (ImGuiBackendFlags_RendererHasTextures): the font atlas is
// created, updated and destroyed on request. The platform half (SDL3 input) lives in engine/app.
#include "render/renderer.h"

#include "assets/assets.h"

#include <imgui.h>

#include <algorithm>
#include <cstring>

namespace kairn {

namespace {
struct UiConstants {
    float scale[2], translate[2];
    uint32_t vertexOffset, indexOffset, pad[2];
};
} // namespace

void Renderer::updateUiTextures(void* p) {
    ImDrawData* dd = (ImDrawData*)p;
    if (!dd->Textures) return;
    for (ImTextureData* tex : *dd->Textures) {
        if (tex->Status == ImTextureStatus_OK) continue;
        if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates) {
            if (tex->Status == ImTextureStatus_WantCreate) {
                rhi::TextureHandle h = device_->createTexture({.width = (uint32_t)tex->Width,
                                                               .height = (uint32_t)tex->Height,
                                                               .format = rhi::Format::RGBA8_UNORM,
                                                               .label = "imgui"});
                uiTextures_.push_back(h);
                tex->SetTexID((ImTextureID)h.id);
            }
            // Whole-texture upload: the atlas changes rarely (new glyph sizes), so partial updates aren't worth it.
            device_->uploadTexture({(uint32_t)tex->TexID}, tex->GetPixels(), (size_t)tex->GetPitch());
            tex->SetStatus(ImTextureStatus_OK);
        } else if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0) {
            rhi::TextureHandle h{(uint32_t)tex->TexID};
            std::erase_if(uiTextures_, [&](rhi::TextureHandle t) { return t.id == h.id; });
            if (h) device_->destroyTexture(h);
            tex->SetTexID(ImTextureID_Invalid);
            tex->SetStatus(ImTextureStatus_Destroyed);
        }
    }
}

void Renderer::drawUi(rhi::CommandList* cmd, void* p, rhi::TextureHandle target) {
    ImDrawData* dd = (ImDrawData*)p;
    updateUiTextures(dd);
    if (!uiSet_[0] || dd->TotalVtxCount == 0 || dd->DisplaySize.x <= 0) return;
    float fbW = dd->DisplaySize.x * dd->FramebufferScale.x, fbH = dd->DisplaySize.y * dd->FramebufferScale.y;
    rhi::RenderPassDesc rp;
    rp.color = target;
    rp.clear = false;
    cmd->beginRenderPass(rp);
    cmd->setPipeline(uiSet_[0]);
    cmd->setCullMode(rhi::CullMode::None);
    cmd->setViewport(0, 0, fbW, fbH);
    cmd->setSampler(0, linearClamp_);
    UiConstants c{};
    c.scale[0] = 2.f / dd->DisplaySize.x;
    c.scale[1] = -2.f / dd->DisplaySize.y;
    c.translate[0] = -1.f - dd->DisplayPos.x * c.scale[0];
    c.translate[1] = 1.f - dd->DisplayPos.y * c.scale[1];
    static_assert(sizeof(ImDrawVert) == 20 && sizeof(ImDrawIdx) == 4, "ui.slang expects 20-byte vertices, 32-bit indices");
    for (const ImDrawList* list : dd->CmdLists) {
        cmd->setData(0, list->VtxBuffer.Data, list->VtxBuffer.Size * sizeof(ImDrawVert));
        cmd->setData(1, list->IdxBuffer.Data, list->IdxBuffer.Size * sizeof(ImDrawIdx));
        for (const ImDrawCmd& dc : list->CmdBuffer) {
            if (dc.UserCallback) {
                if (dc.UserCallback != ImGui::GetPlatformIO().DrawCallback_ResetRenderState) dc.UserCallback(list, &dc);
                continue;
            }
            float sx = dd->FramebufferScale.x, sy = dd->FramebufferScale.y;
            float x0 = (dc.ClipRect.x - dd->DisplayPos.x) * sx, y0 = (dc.ClipRect.y - dd->DisplayPos.y) * sy;
            float x1 = (dc.ClipRect.z - dd->DisplayPos.x) * sx, y1 = (dc.ClipRect.w - dd->DisplayPos.y) * sy;
            x0 = std::max(x0, 0.f);
            y0 = std::max(y0, 0.f);
            x1 = std::min(x1, fbW);
            y1 = std::min(y1, fbH);
            if (x1 <= x0 || y1 <= y0) continue;
            cmd->setScissor((int)x0, (int)y0, (int)(x1 - x0 + 0.5f), (int)(y1 - y0 + 0.5f));
            rhi::TextureHandle tex{(uint32_t)dc.GetTexID()};
            cmd->setTexture(0, tex ? tex : assets_->white());
            c.vertexOffset = dc.VtxOffset;
            c.indexOffset = dc.IdxOffset;
            cmd->setData(2, &c, sizeof(c));
            cmd->draw(dc.ElemCount);
        }
    }
    cmd->setScissor(0, 0, 0, 0);
    cmd->endRenderPass();
}

} // namespace kairn
