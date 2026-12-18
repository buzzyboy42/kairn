#include "assets/textures.h"

#include <stb_image.h>
#define STB_DXT_IMPLEMENTATION
#include <stb_dxt.h>

#include <algorithm>
#include <cmath>
#include <format>

namespace kairn {

namespace {

float toLinear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float toSrgb(float v) {
    v = std::clamp(v, 0.f, 1.f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
}

struct Float4Image {
    uint32_t w, h;
    std::vector<float> px; // RGBA, linear (colour), [-1,1] xyz (normal maps), or raw [0,1] (data)
};

// 2x2 box down to half size (odd sizes clamp the last row and column).
Float4Image half(const Float4Image& in, TexUse use) {
    Float4Image o{std::max(1u, in.w / 2), std::max(1u, in.h / 2), {}};
    o.px.resize((size_t)o.w * o.h * 4);
    for (uint32_t y = 0; y < o.h; ++y)
        for (uint32_t x = 0; x < o.w; ++x) {
            float acc[4] = {};
            for (uint32_t dy = 0; dy < 2; ++dy)
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    uint32_t sx = std::min(in.w - 1, x * 2 + dx), sy = std::min(in.h - 1, y * 2 + dy);
                    const float* p = &in.px[((size_t)sy * in.w + sx) * 4];
                    for (int c = 0; c < 4; ++c) acc[c] += p[c];
                }
            float* d = &o.px[((size_t)y * o.w + x) * 4];
            for (int c = 0; c < 4; ++c) d[c] = acc[c] * 0.25f;
            if (use == TexUse::Normal) {
                float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (l > 1e-5f)
                    for (int c = 0; c < 3; ++c) d[c] /= l;
            }
        }
    return o;
}

// Back to 8-bit RGBA in the texture's own encoding.
std::vector<uint8_t> to8(const Float4Image& im, TexUse use, bool srgb) {
    std::vector<uint8_t> out((size_t)im.w * im.h * 4);
    for (size_t i = 0; i < (size_t)im.w * im.h; ++i)
        for (int c = 0; c < 4; ++c) {
            float v = im.px[i * 4 + c];
            if (use == TexUse::Normal && c < 3) v = v * 0.5f + 0.5f;
            else if (srgb && c < 3) v = toSrgb(v);
            out[i * 4 + c] = (uint8_t)std::lround(std::clamp(v, 0.f, 1.f) * 255.f);
        }
    return out;
}

// One level of RGBA8 into 4x4 blocks (edge blocks repeat the last pixels).
std::vector<uint8_t> compress(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, rhi::Format f) {
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bytes = rhi::blockBytes(f);
    std::vector<uint8_t> out((size_t)bw * bh * bytes);
    for (uint32_t by = 0; by < bh; ++by)
        for (uint32_t bx = 0; bx < bw; ++bx) {
            uint8_t block[64], r[16], rg[32];
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 4; ++x) {
                    uint32_t sx = std::min(w - 1, bx * 4 + x), sy = std::min(h - 1, by * 4 + y);
                    const uint8_t* p = &rgba[((size_t)sy * w + sx) * 4];
                    int k = y * 4 + x;
                    std::copy(p, p + 4, block + k * 4);
                    r[k] = p[0];
                    rg[k * 2] = p[0];
                    rg[k * 2 + 1] = p[1];
                }
            uint8_t* d = &out[((size_t)by * bw + bx) * bytes];
            switch (f) {
            case rhi::Format::BC1_UNORM:
            case rhi::Format::BC1_SRGB: stb_compress_dxt_block(d, block, 0, STB_DXT_HIGHQUAL); break;
            case rhi::Format::BC3_UNORM:
            case rhi::Format::BC3_SRGB: stb_compress_dxt_block(d, block, 1, STB_DXT_HIGHQUAL); break;
            case rhi::Format::BC4_UNORM: stb_compress_bc4_block(d, r); break;
            default: stb_compress_bc5_block(d, rg); break;
            }
        }
    return out;
}

} // namespace

ReadyImage buildImage(const ImageSource& src, TexUse use, bool bc) {
    ReadyImage out;
    int w = 0, h = 0, comp = 0;
    stbi_uc* px = !src.bytes.empty() ? stbi_load_from_memory(src.bytes.data(), (int)src.bytes.size(), &w, &h, &comp, 4)
                                     : stbi_load(src.file.string().c_str(), &w, &h, &comp, 4);
    if (!px) {
        out.error = std::format("image {}: {}", src.file.empty() ? "(embedded)" : src.file.filename().string(),
                                stbi_failure_reason() ? stbi_failure_reason() : "decode failed");
        return out;
    }
    out.w = (uint32_t)w;
    out.h = (uint32_t)h;
    bool srgb = src.srgb && use == TexUse::Color;
    bool alpha = false;
    Float4Image im{out.w, out.h, {}};
    im.px.resize((size_t)w * h * 4);
    float lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = srgb ? toLinear(i / 255.f) : i / 255.f;
    double sum[3] = {};
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        for (int c = 0; c < 3; ++c) {
            float v = use == TexUse::Normal ? px[i * 4 + c] / 127.5f - 1.f : lut[px[i * 4 + c]];
            im.px[i * 4 + c] = v;
        }
        im.px[i * 4 + 3] = px[i * 4 + 3] / 255.f;
        if (px[i * 4 + 3] < 250) alpha = true;
        if (use != TexUse::Normal)
            for (int c = 0; c < 3; ++c) sum[c] += src.srgb ? toLinear(px[i * 4 + c] / 255.f) : px[i * 4 + c] / 255.f;
    }
    if (use != TexUse::Normal) {
        double n = std::max(1.0, (double)w * h);
        out.mean = {(float)(sum[0] / n), (float)(sum[1] / n), (float)(sum[2] / n)};
    }
    if (use == TexUse::Normal) // unpacked normals renormalised once so the mips average unit vectors
        for (size_t i = 0; i < (size_t)w * h; ++i) {
            float* p = &im.px[i * 4];
            float l = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            if (l > 1e-5f)
                for (int c = 0; c < 3; ++c) p[c] /= l;
        }

    using F = rhi::Format;
    F f = !bc ? (srgb ? F::RGBA8_SRGB : F::RGBA8_UNORM)
        : use == TexUse::Normal ? F::BC5_UNORM
        : alpha ? (srgb ? F::BC3_SRGB : F::BC3_UNORM)
                : (srgb ? F::BC1_SRGB : F::BC1_UNORM);
    out.format = f;
    for (;;) {
        // Mip 0 is the decoded file itself (no round trip through floats).
        std::vector<uint8_t> rgba = out.levels.empty() && use != TexUse::Normal
                                        ? std::vector<uint8_t>(px, px + (size_t)w * h * 4)
                                        : to8(im, use, srgb);
        out.levels.push_back(bc ? compress(rgba, im.w, im.h, f) : std::move(rgba));
        if (im.w == 1 && im.h == 1) break;
        im = half(im, use);
    }
    stbi_image_free(px);
    return out;
}

} // namespace kairn
