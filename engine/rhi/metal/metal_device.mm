// Metal backend for the Kairn RHI. This is the only file allowed to talk to Metal.
#include "rhi/rhi.h"
#include "core/log.h"

#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace kairn::rhi {
namespace {

MTLPixelFormat toMtl(Format f) {
    switch (f) {
    case Format::BGRA8_UNORM: return MTLPixelFormatBGRA8Unorm;
    case Format::RGBA8_UNORM: return MTLPixelFormatRGBA8Unorm;
    case Format::RGBA8_SRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
    case Format::R16_FLOAT: return MTLPixelFormatR16Float;
    case Format::R32_FLOAT: return MTLPixelFormatR32Float;
    case Format::RG16_FLOAT: return MTLPixelFormatRG16Float;
    case Format::RG11B10_FLOAT: return MTLPixelFormatRG11B10Float;
    case Format::RGBA16_FLOAT: return MTLPixelFormatRGBA16Float;
    case Format::D32_FLOAT: return MTLPixelFormatDepth32Float;
    case Format::BC1_UNORM: return MTLPixelFormatBC1_RGBA;
    case Format::BC1_SRGB: return MTLPixelFormatBC1_RGBA_sRGB;
    case Format::BC3_UNORM: return MTLPixelFormatBC3_RGBA;
    case Format::BC3_SRGB: return MTLPixelFormatBC3_RGBA_sRGB;
    case Format::BC4_UNORM: return MTLPixelFormatBC4_RUnorm;
    case Format::BC5_UNORM: return MTLPixelFormatBC5_RGUnorm;
    default: return MTLPixelFormatInvalid;
    }
}

size_t bytesPerPixel(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR16Float: return 2;
    case MTLPixelFormatRGBA16Float: return 8;
    default: return 4;
    }
}

MTLCompareFunction toMtl(CompareOp op) {
    switch (op) {
    case CompareOp::Always: return MTLCompareFunctionAlways;
    case CompareOp::Greater: return MTLCompareFunctionGreater;
    case CompareOp::GreaterEqual: return MTLCompareFunctionGreaterEqual;
    case CompareOp::Less: return MTLCompareFunctionLess;
    case CompareOp::LessEqual: return MTLCompareFunctionLessEqual;
    case CompareOp::Equal: return MTLCompareFunctionEqual;
    }
    return MTLCompareFunctionAlways;
}

MTLSamplerAddressMode toMtl(AddressMode a) {
    switch (a) {
    case AddressMode::Repeat: return MTLSamplerAddressModeRepeat;
    case AddressMode::Clamp: return MTLSamplerAddressModeClampToEdge;
    case AddressMode::Mirror: return MTLSamplerAddressModeMirrorRepeat;
    }
    return MTLSamplerAddressModeRepeat;
}

constexpr size_t kArenaSize = 4 * 1024 * 1024;
constexpr size_t kInlineBytesLimit = 4096; // Metal setVertexBytes limit
constexpr uint32_t kFramesInFlight = 3;

// Bump allocator over one shared MTLBuffer. Owned by a command list until its GPU work completes.
struct Arena {
    id<MTLBuffer> buffer;
    size_t offset = 0;
};

// Acceleration structures. A top level rotates through kFramesInFlight copies, so rebuilding it never touches one
// a frame still in flight is reading.
struct AccelObj {
    bool top = false;
    id<MTLAccelerationStructure> as = nil; // bottom level
    MTLPrimitiveAccelerationStructureDescriptor* refitDesc = nil; // refittable bottom levels: geometry for refits
    id<MTLBuffer> refitScratch = nil;
    uint32_t vertexCount = 0;
    struct Copy {
        id<MTLAccelerationStructure> as = nil;
        id<MTLBuffer> scratch = nil;
        std::vector<id<MTLAccelerationStructure>> blas; // bottom levels referenced by the last build
    };
    Copy copies[3];
    int current = -1; // copy built last; -1 = never built
};

struct PipelineObj {
    id<MTLRenderPipelineState> state;
    id<MTLDepthStencilState> depth; // nil if the pipeline has no depth attachment
};

template <class T>
uint32_t poolAlloc(std::vector<T>& pool, std::vector<uint32_t>& freeList, T obj) {
    if (!freeList.empty()) {
        uint32_t id = freeList.back();
        freeList.pop_back();
        pool[id] = obj;
        return id;
    }
    pool.push_back(obj);
    return (uint32_t)pool.size() - 1;
}

class MetalDevice;

class MetalCommandList final : public CommandList {
public:
    explicit MetalCommandList(MetalDevice* dev) : dev_(dev) {}
    void begin(id<MTLCommandBuffer> cb, bool profile = false) {
        cb_ = cb;
        arenas_.clear();
        profiling_ = profile;
        segments_.clear();
    }
    // Profiling splits the work into one command buffer per mark; their GPU start/end times give pass timings.
    void mark(const char* label) override;
    std::vector<std::pair<std::string, id<MTLCommandBuffer>>> takeSegments() { return std::move(segments_); }
    id<MTLCommandBuffer> commandBuffer() const { return cb_; }
    std::vector<Arena*> takeArenas() { return std::move(arenas_); }

    void beginRenderPass(const RenderPassDesc& desc) override;
    void endRenderPass() override {
        [enc_ endEncoding];
        enc_ = nil;
    }
    bool profiling_ = false;
    std::vector<std::pair<std::string, id<MTLCommandBuffer>>> segments_;
    void setPipeline(PipelineHandle p) override;
    void setCullMode(CullMode m) override {
        [enc_ setCullMode:m == CullMode::None ? MTLCullModeNone : m == CullMode::Back ? MTLCullModeBack : MTLCullModeFront];
    }
    void setViewport(float x, float y, float w, float h) override {
        [enc_ setViewport:(MTLViewport){x, y, w, h, 0.0, 1.0}];
    }
    void setScissor(int x, int y, int w, int h) override {
        int x0 = std::clamp(x, 0, (int)passW_), y0 = std::clamp(y, 0, (int)passH_);
        int x1 = w > 0 ? std::clamp(x + w, x0, (int)passW_) : (int)passW_;
        int y1 = h > 0 ? std::clamp(y + h, y0, (int)passH_) : (int)passH_;
        [enc_ setScissorRect:(MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}];
    }
    uint32_t passW_ = 0, passH_ = 0;
    void setDepthBias(float constant, float slope, float clamp) override {
        [enc_ setDepthBias:constant slopeScale:slope clamp:clamp];
    }
    void generateMips(TextureHandle t) override;
    void setBlendColor(float r, float g, float b, float a) override { [enc_ setBlendColorRed:r green:g blue:b alpha:a]; }
    void setWireframe(bool on) override { [enc_ setTriangleFillMode:on ? MTLTriangleFillModeLines : MTLTriangleFillModeFill]; }
    void upscale(TemporalUpscaler* u, const UpscaleParams& p) override;
    void setData(uint32_t slot, const void* data, size_t size) override;
    void buildTlas(AccelHandle tlas, const TlasInstance* instances, uint32_t count) override;
    void refitBlas(const BlasRefit* refits, uint32_t count) override;
    void setAccel(uint32_t slot, AccelHandle tlas) override;
    // Copy into this list's upload arena (alive until the GPU finishes it).
    bool transient(const void* data, size_t size, __strong id<MTLBuffer>& buf, size_t& offset);
    void setBuffer(uint32_t slot, BufferHandle b, size_t offset) override;
    void setTexture(uint32_t slot, TextureHandle t) override;
    void setVertexTexture(uint32_t slot, TextureHandle t) override;
    void setSampler(uint32_t slot, SamplerHandle s) override;
    void draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex) override {
        [enc_ drawPrimitives:MTLPrimitiveTypeTriangle
                 vertexStart:firstVertex
                 vertexCount:vertexCount
               instanceCount:instanceCount];
    }
    void drawIndexed(BufferHandle indices, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex,
                     uint32_t instanceCount) override;

private:
    MetalDevice* dev_;
    id<MTLCommandBuffer> cb_ = nil;
    id<MTLRenderCommandEncoder> enc_ = nil;
    std::vector<Arena*> arenas_;
};

class MetalDevice final : public Device {
public:
    MetalDevice(SDL_Window* window) : frameCmd_(this), immCmd_(this) {
        device_ = MTLCreateSystemDefaultDevice();
        queue_ = [device_ newCommandQueue];
        view_ = SDL_Metal_CreateView(window);
        layer_ = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(view_);
        layer_.device = device_;
        layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer_.framebufferOnly = YES;
        layer_.maximumDrawableCount = kFramesInFlight;
        frameSemaphore_ = dispatch_semaphore_create(kFramesInFlight);

        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        resize((uint32_t)w, (uint32_t)h);

        textures_.push_back(nil);  // slot 0 = invalid
        textures_.push_back(nil);  // slot 1 = current drawable
        backbuffer_ = TextureHandle{1};
        pipelines_.push_back({});
        buffers_.push_back(nil);
        samplers_.push_back(nil);

        info_.backend = "Metal";
        info_.gpuName = device_.name.UTF8String;
        info_.rayTracing = device_.supportsRaytracing && device_.supportsRaytracingFromRender;
        info_.bcTextures = device_.supportsBCTextureCompression;
        accels_.push_back({});
        info_.recommendedMemoryBytes = device_.recommendedMaxWorkingSetSize;
    }

    ~MetalDevice() override {
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        [cb commit];
        [cb waitUntilCompleted];
        if (view_) SDL_Metal_DestroyView(view_);
    }

    const DeviceInfo& info() const override { return info_; }
    const char* shaderTarget() const override { return "metal"; }

    TextureHandle createTexture(const TextureDesc& d) override {
        uint32_t fullChain = 1 + (uint32_t)std::floor(std::log2((double)std::max(d.width, d.height)));
        uint32_t mips = d.mipLevels == 0 ? fullChain : std::min(d.mipLevels, fullChain);
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:toMtl(d.format)
                                                                                      width:d.width
                                                                                     height:d.height
                                                                                  mipmapped:NO];
        td.mipmapLevelCount = mips;
        if (d.depth > 1) {
            td.textureType = MTLTextureType3D;
            td.depth = d.depth;
            td.mipmapLevelCount = 1;
        }
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | (d.renderTarget ? MTLTextureUsageRenderTarget : 0) |
                   (d.storage ? MTLTextureUsageShaderWrite : 0);
        id<MTLTexture> t = [device_ newTextureWithDescriptor:td];
        if (!t) {
            log::error("rhi", "texture allocation failed ({}x{})", d.width, d.height);
            return {};
        }
        if (d.label) t.label = @(d.label);
        return TextureHandle{poolAlloc(textures_, freeTextures_, t)};
    }
    void destroyTexture(TextureHandle h) override {
        if (h.id < 2 || h.id >= textures_.size()) return;
        textures_[h.id] = nil;
        freeTextures_.push_back(h.id);
    }

    void uploadTexture(TextureHandle h, const void* data, size_t rowBytes) override {
        id<MTLTexture> t = texture(h);
        if (!t) return;
        size_t bpp = bytesPerPixel(t.pixelFormat);
        size_t tight = t.width * bpp;
        if (rowBytes == 0) rowBytes = tight;
        id<MTLBuffer> staging = [device_ newBufferWithBytes:data
                                                     length:rowBytes * t.height * t.depth
                                                    options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        cb.label = @"upload";
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:staging
                   sourceOffset:0
              sourceBytesPerRow:rowBytes
            sourceBytesPerImage:rowBytes * t.height
                     sourceSize:MTLSizeMake(t.width, t.height, t.depth)
                      toTexture:t
               destinationSlice:0
               destinationLevel:0
              destinationOrigin:MTLOriginMake(0, 0, 0)];
        if (t.mipmapLevelCount > 1) [blit generateMipmapsForTexture:t];
        [blit endEncoding];
        [cb commit]; // command buffers retain `staging` until completion
    }

    void uploadTextureLevel(TextureHandle h, uint32_t level, const void* data, size_t size) override {
        id<MTLTexture> t = texture(h);
        if (!t || level >= t.mipmapLevelCount || !data || !size) return;
        NSUInteger w = std::max<NSUInteger>(1, t.width >> level), hgt = std::max<NSUInteger>(1, t.height >> level);
        MTLPixelFormat f = t.pixelFormat;
        bool bc = f == MTLPixelFormatBC1_RGBA || f == MTLPixelFormatBC1_RGBA_sRGB || f == MTLPixelFormatBC3_RGBA ||
                  f == MTLPixelFormatBC3_RGBA_sRGB || f == MTLPixelFormatBC4_RUnorm || f == MTLPixelFormatBC5_RGUnorm;
        size_t rowBytes, rows;
        if (bc) {
            size_t block = (f == MTLPixelFormatBC1_RGBA || f == MTLPixelFormatBC1_RGBA_sRGB || f == MTLPixelFormatBC4_RUnorm) ? 8 : 16;
            rowBytes = ((w + 3) / 4) * block;
            rows = (hgt + 3) / 4;
        } else {
            rowBytes = w * bytesPerPixel(f);
            rows = hgt;
        }
        if (size < rowBytes * rows) {
            log::error("rhi", "texture level {} upload: {} bytes, needs {}", level, size, rowBytes * rows);
            return;
        }
        id<MTLBuffer> staging = [device_ newBufferWithBytes:data length:rowBytes * rows options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        cb.label = @"upload level";
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:staging
                   sourceOffset:0
              sourceBytesPerRow:rowBytes
            sourceBytesPerImage:rowBytes * rows
                     sourceSize:MTLSizeMake(w, hgt, 1)
                      toTexture:t
               destinationSlice:0
               destinationLevel:level
              destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [cb commit];
    }

    void copyTextureLevel(TextureHandle src, uint32_t srcLevel, TextureHandle dst, uint32_t dstLevel) override {
        id<MTLTexture> s = texture(src), d = texture(dst);
        if (!s || !d || srcLevel >= s.mipmapLevelCount || dstLevel >= d.mipmapLevelCount) return;
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        cb.label = @"copy level";
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:s sourceSlice:0 sourceLevel:srcLevel toTexture:d destinationSlice:0 destinationLevel:dstLevel
                   sliceCount:1 levelCount:1];
        [blit endEncoding];
        [cb commit];
    }

    void swapTextures(TextureHandle a, TextureHandle b) override {
        if (a.id < 2 || b.id < 2 || a.id >= textures_.size() || b.id >= textures_.size()) return;
        std::swap(textures_[a.id], textures_[b.id]);
    }

    BufferHandle createBuffer(const BufferDesc& d) override {
        // Apple GPUs have unified memory: shared storage is zero-copy.
        id<MTLBuffer> b = d.data ? [device_ newBufferWithBytes:d.data length:d.size options:MTLResourceStorageModeShared]
                                 : [device_ newBufferWithLength:d.size options:MTLResourceStorageModeShared];
        if (!b) {
            log::error("rhi", "buffer allocation failed ({} bytes)", d.size);
            return {};
        }
        if (d.label) b.label = @(d.label);
        return BufferHandle{poolAlloc(buffers_, freeBuffers_, b)};
    }
    void destroyBuffer(BufferHandle h) override {
        if (h.id == 0 || h.id >= buffers_.size()) return;
        buffers_[h.id] = nil;
        freeBuffers_.push_back(h.id);
    }

    SamplerHandle createSampler(const SamplerDesc& d) override {
        MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
        MTLSamplerMinMagFilter f = d.filter == Filter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.minFilter = f;
        sd.magFilter = f;
        sd.mipFilter = d.filter == Filter::Linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = toMtl(d.address);
        if (d.clampV) sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.maxAnisotropy = std::clamp<uint32_t>(d.maxAnisotropy, 1, 16);
        if (d.compare != CompareOp::Always) {
            sd.compareFunction = toMtl(d.compare);
            sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
            sd.maxAnisotropy = 1;
        }
        return SamplerHandle{poolAlloc(samplers_, freeSamplers_, [device_ newSamplerStateWithDescriptor:sd])};
    }

    PipelineHandle createPipeline(const GraphicsPipelineDesc& d, std::string& error) override {
        NSError* err = nil;
        MTLCompileOptions* opts = [MTLCompileOptions new];
        opts.mathMode = MTLMathModeFast;
        id<MTLLibrary> lib = [device_ newLibraryWithSource:@(d.source.c_str()) options:opts error:&err];
        if (!lib) {
            error = err ? err.localizedDescription.UTF8String : "unknown MSL compile error";
            return {};
        }
        id<MTLFunction> vs = [lib newFunctionWithName:@(d.vertexEntry.c_str())];
        id<MTLFunction> fs = d.fragmentEntry.empty() ? nil : [lib newFunctionWithName:@(d.fragmentEntry.c_str())];
        if (!vs || (!fs && !d.fragmentEntry.empty())) {
            error = "entry point not found: " + std::string(!vs ? d.vertexEntry : d.fragmentEntry);
            return {};
        }
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        pd.label = @(d.label.c_str());
        if (d.colorFormat != Format::Unknown) pd.colorAttachments[0].pixelFormat = toMtl(d.colorFormat);
        if (d.colorFormat1 != Format::Unknown) pd.colorAttachments[1].pixelFormat = toMtl(d.colorFormat1);
        if (d.colorFormat2 != Format::Unknown) pd.colorAttachments[2].pixelFormat = toMtl(d.colorFormat2);
        if (d.colorFormat3 != Format::Unknown) pd.colorAttachments[3].pixelFormat = toMtl(d.colorFormat3);
        if (d.depthFormat != Format::Unknown) pd.depthAttachmentPixelFormat = toMtl(d.depthFormat);
        if (d.blend != GraphicsPipelineDesc::Blend::None) {
            auto* ca = pd.colorAttachments[0];
            bool add = d.blend == GraphicsPipelineDesc::Blend::Additive;
            ca.blendingEnabled = YES;
            if (d.blend == GraphicsPipelineDesc::Blend::Premultiplied) {
                ca.sourceRGBBlendFactor = MTLBlendFactorOne;
                ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
                ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            } else if (d.blend == GraphicsPipelineDesc::Blend::Constant) {
                ca.sourceRGBBlendFactor = MTLBlendFactorBlendColor;
                ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
                ca.sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha;
                ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
            } else {
            ca.sourceRGBBlendFactor = add ? MTLBlendFactorOne : MTLBlendFactorSourceAlpha;
            ca.destinationRGBBlendFactor = add ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
            ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
            ca.destinationAlphaBlendFactor = add ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
            }
        }
        PipelineObj obj;
        obj.state = [device_ newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!obj.state) {
            error = err ? err.localizedDescription.UTF8String : "unknown pipeline error";
            return {};
        }
        if (d.depthFormat != Format::Unknown) {
            MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = toMtl(d.depthCompare);
            dd.depthWriteEnabled = d.depthWrite;
            obj.depth = [device_ newDepthStencilStateWithDescriptor:dd];
        }
        return PipelineHandle{poolAlloc(pipelines_, freePipelines_, obj)};
    }
    std::unique_ptr<TemporalUpscaler> createUpscaler(const UpscalerDesc& d, std::string& error) override;

    AccelHandle createBlas(const BlasDesc& d) override {
        if (!info_.rayTracing || d.indexCount < 3) return {};
        MTLAccelerationStructureTriangleGeometryDescriptor* g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        g.vertexBuffer = buffer(d.vertices);
        g.vertexStride = d.vertexStride;
        g.vertexFormat = MTLAttributeFormatFloat3;
        g.indexBuffer = buffer(d.indices);
        g.indexType = MTLIndexTypeUInt32;
        g.triangleCount = d.indexCount / 3;
        g.opaque = YES;
        MTLPrimitiveAccelerationStructureDescriptor* desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        desc.geometryDescriptors = @[ g ];
        if (d.refittable) desc.usage = MTLAccelerationStructureUsageRefit;
        MTLAccelerationStructureSizes sizes = [device_ accelerationStructureSizesWithDescriptor:desc];
        id<MTLAccelerationStructure> as = [device_ newAccelerationStructureWithSize:sizes.accelerationStructureSize];
        id<MTLBuffer> scratch = [device_ newBufferWithLength:std::max<NSUInteger>(sizes.buildScratchBufferSize, 16)
                                                     options:MTLResourceStorageModePrivate];
        if (!as || !scratch) {
            log::error("rhi", "acceleration structure allocation failed ({} triangles)", d.indexCount / 3);
            return {};
        }
        if (d.label) as.label = @(d.label);
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        cb.label = @"blas build";
        id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
        [enc buildAccelerationStructure:as descriptor:desc scratchBuffer:scratch scratchBufferOffset:0];
        [enc endEncoding];
        [cb commit]; // retains the geometry buffers and scratch until done
        AccelObj obj;
        obj.as = as;
        if (d.refittable) {
            obj.refitDesc = desc; // keeps the index buffer alive
            obj.vertexCount = d.vertexCount;
            obj.refitScratch = [device_ newBufferWithLength:std::max<NSUInteger>(sizes.refitScratchBufferSize, 16)
                                                    options:MTLResourceStorageModePrivate];
        }
        return AccelHandle{poolAlloc(accels_, freeAccels_, obj)};
    }
    AccelHandle createTlas() override {
        if (!info_.rayTracing) return {};
        AccelObj obj;
        obj.top = true;
        return AccelHandle{poolAlloc(accels_, freeAccels_, obj)};
    }
    void destroyAccel(AccelHandle h) override {
        if (h.id == 0 || h.id >= accels_.size()) return;
        accels_[h.id] = {};
        freeAccels_.push_back(h.id);
    }
    AccelObj* accel(AccelHandle h) { return h.id && h.id < accels_.size() ? &accels_[h.id] : nullptr; }
    id<MTLDevice> mtl() const { return device_; }

    void upscalerScaleRange(float& lo, float& hi) const override {
        lo = hi = 0;
        if (![MTLFXTemporalScalerDescriptor supportsDevice:device_]) return;
        lo = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device_];
        hi = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device_];
    }
    void destroyPipeline(PipelineHandle h) override {
        if (h.id == 0 || h.id >= pipelines_.size()) return;
        pipelines_[h.id] = {};
        freePipelines_.push_back(h.id);
    }

    CommandList* beginFrame() override {
        dispatch_semaphore_wait(frameSemaphore_, DISPATCH_TIME_FOREVER);
        drawable_ = [layer_ nextDrawable];
        if (!drawable_) {
            dispatch_semaphore_signal(frameSemaphore_);
            return nullptr;
        }
        textures_[backbuffer_.id] = drawable_.texture;
        frameCmd_.begin([queue_ commandBuffer]);
        return &frameCmd_;
    }
    TextureHandle backbuffer() const override { return backbuffer_; }
    Format backbufferFormat() const override { return Format::BGRA8_UNORM; }

    void endFrame() override {
        id<MTLCommandBuffer> cb = frameCmd_.commandBuffer();
        [cb presentDrawable:drawable_];
        auto arenas = frameCmd_.takeArenas();
        dispatch_semaphore_t sem = frameSemaphore_;
        std::atomic<float>* gpuMs = &gpuMs_;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            gpuMs->store((float)((done.GPUEndTime - done.GPUStartTime) * 1000.0));
            releaseArenas(arenas);
            dispatch_semaphore_signal(sem);
        }];
        [cb commit];
        textures_[backbuffer_.id] = nil;
        drawable_ = nil;
    }

    void resize(uint32_t w, uint32_t h) override {
        if (w == 0 || h == 0) return;
        layer_.drawableSize = CGSizeMake(w, h);
    }

    CommandList* beginImmediate(bool profile) override {
        immCmd_.begin([queue_ commandBuffer], profile);
        return &immCmd_;
    }
    id<MTLCommandQueue> queue() const { return queue_; }
    void submitImmediateAndWait() override {
        id<MTLCommandBuffer> cb = immCmd_.commandBuffer();
        [cb commit];
        [cb waitUntilCompleted];
        auto segments = immCmd_.takeSegments();
        if (!segments.empty()) {
            segments.push_back({"other", cb});
            immProfile_.clear();
            for (auto& [label, scb] : segments) [scb waitUntilCompleted];
            // Consecutive command buffers overlap on the GPU, so each pass counts from the previous one's end.
            double prevEnd = segments.front().second.GPUStartTime;
            for (auto& [label, scb] : segments) {
                immProfile_.push_back({label, (float)(std::max(0.0, scb.GPUEndTime - prevEnd) * 1000.0)});
                prevEnd = std::max(prevEnd, (double)scb.GPUEndTime);
            }
            immGpuMs_ = (float)((cb.GPUEndTime - segments.front().second.GPUStartTime) * 1000.0);
        } else {
            immGpuMs_ = (float)((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
        }
        releaseArenas(immCmd_.takeArenas());
        if (cb.error) log::error("rhi", "immediate command buffer failed: {}", cb.error.localizedDescription.UTF8String);
    }

    bool readTexture(TextureHandle h, std::vector<uint8_t>& out, uint32_t& w, uint32_t& hgt) override {
        id<MTLTexture> t = texture(h);
        if (!t) return false;
        w = (uint32_t)t.width;
        hgt = (uint32_t)t.height;
        size_t rowBytes = (size_t)w * 4;
        id<MTLBuffer> buf = [device_ newBufferWithLength:rowBytes * hgt options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue_ commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:t
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(w, hgt, 1)
                            toBuffer:buf
                   destinationOffset:0
              destinationBytesPerRow:rowBytes
            destinationBytesPerImage:rowBytes * hgt];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        out.assign((const uint8_t*)buf.contents, (const uint8_t*)buf.contents + rowBytes * hgt);
        return true;
    }

    float lastGpuMs() const override { return gpuMs_.load(); }
    float lastImmediateGpuMs() const override { return immGpuMs_; }
    std::vector<std::pair<std::string, float>> lastImmediateProfile() const override { return immProfile_; }
    uint64_t allocatedBytes() const override { return device_.currentAllocatedSize; }

    // --- used by MetalCommandList ---
    id<MTLTexture> texture(TextureHandle h) const { return h.id < textures_.size() ? textures_[h.id] : nil; }
    id<MTLBuffer> buffer(BufferHandle h) const { return h.id < buffers_.size() ? buffers_[h.id] : nil; }
    id<MTLSamplerState> sampler(SamplerHandle h) const { return h.id < samplers_.size() ? samplers_[h.id] : nil; }
    const PipelineObj* pipeline(PipelineHandle h) const {
        return h.id && h.id < pipelines_.size() ? &pipelines_[h.id] : nullptr;
    }
    Arena* acquireArena() {
        std::lock_guard lock(arenaMutex_);
        if (!freeArenas_.empty()) {
            Arena* a = freeArenas_.back();
            freeArenas_.pop_back();
            a->offset = 0;
            return a;
        }
        Arena* a = new Arena;
        a->buffer = [device_ newBufferWithLength:kArenaSize options:MTLResourceStorageModeShared];
        return a;
    }
    void releaseArenas(const std::vector<Arena*>& arenas) {
        std::lock_guard lock(arenaMutex_);
        freeArenas_.insert(freeArenas_.end(), arenas.begin(), arenas.end());
    }

private:
    id<MTLDevice> device_;
    id<MTLCommandQueue> queue_;
    SDL_MetalView view_ = nullptr;
    CAMetalLayer* layer_ = nil;
    id<CAMetalDrawable> drawable_ = nil;
    dispatch_semaphore_t frameSemaphore_;
    DeviceInfo info_;
    TextureHandle backbuffer_;
    std::vector<id<MTLTexture>> textures_;
    std::vector<uint32_t> freeTextures_;
    std::vector<PipelineObj> pipelines_;
    std::vector<uint32_t> freePipelines_;
    std::vector<id<MTLBuffer>> buffers_;
    std::vector<uint32_t> freeBuffers_;
    std::vector<id<MTLSamplerState>> samplers_;
    std::vector<uint32_t> freeSamplers_;
    std::vector<AccelObj> accels_;
    std::vector<uint32_t> freeAccels_;
    MetalCommandList frameCmd_, immCmd_;
    std::mutex arenaMutex_;
    std::vector<Arena*> freeArenas_;
    std::atomic<float> gpuMs_{0};
    float immGpuMs_ = 0;
    std::vector<std::pair<std::string, float>> immProfile_;
};

void MetalCommandList::beginRenderPass(const RenderPassDesc& desc) {
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    if (desc.color) {
        rp.colorAttachments[0].texture = dev_->texture(desc.color);
        rp.colorAttachments[0].loadAction = desc.clear ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor =
            MTLClearColorMake(desc.clearColor[0], desc.clearColor[1], desc.clearColor[2], desc.clearColor[3]);
    }
    TextureHandle extra[3] = {desc.color1, desc.color2, desc.color3};
    for (int k = 0; k < 3; ++k) {
        if (!extra[k]) continue;
        rp.colorAttachments[k + 1].texture = dev_->texture(extra[k]);
        rp.colorAttachments[k + 1].loadAction = desc.loadExtra ? MTLLoadActionLoad : MTLLoadActionClear;
        rp.colorAttachments[k + 1].storeAction = MTLStoreActionStore;
        rp.colorAttachments[k + 1].clearColor = MTLClearColorMake(0, 0, 0, 0);
    }
    if (desc.depth) {
        rp.depthAttachment.texture = dev_->texture(desc.depth);
        rp.depthAttachment.loadAction = desc.clear ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.depthAttachment.storeAction = desc.storeDepth ? MTLStoreActionStore : MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = desc.clearDepth;
    }
    id<MTLTexture> target = desc.color ? dev_->texture(desc.color) : desc.depth ? dev_->texture(desc.depth) : nil;
    passW_ = target ? (uint32_t)target.width : 0;
    passH_ = target ? (uint32_t)target.height : 0;
    enc_ = [cb_ renderCommandEncoderWithDescriptor:rp];
    [enc_ setFrontFacingWinding:MTLWindingCounterClockwise];
}

class MetalUpscaler final : public TemporalUpscaler {
public:
    MetalUpscaler(id<MTLFXTemporalScaler> s, const UpscalerDesc& d) : scaler(s), d_(d) {}
    const UpscalerDesc& desc() const override { return d_; }
    id<MTLFXTemporalScaler> scaler;

private:
    UpscalerDesc d_;
};

std::unique_ptr<TemporalUpscaler> MetalDevice::createUpscaler(const UpscalerDesc& d, std::string& error) {
    if (![MTLFXTemporalScalerDescriptor supportsDevice:device_]) {
        error = "MetalFX temporal scaling is not supported on this GPU";
        return nullptr;
    }
    MTLFXTemporalScalerDescriptor* sd = [MTLFXTemporalScalerDescriptor new];
    sd.colorTextureFormat = toMtl(d.color);
    sd.depthTextureFormat = toMtl(d.depth);
    sd.motionTextureFormat = toMtl(d.motion);
    sd.outputTextureFormat = toMtl(d.output);
    sd.inputWidth = d.inputWidth;
    sd.inputHeight = d.inputHeight;
    sd.outputWidth = d.outputWidth;
    sd.outputHeight = d.outputHeight;
    sd.autoExposureEnabled = NO; // our HDR input is already exposed
    id<MTLFXTemporalScaler> scaler = [sd newTemporalScalerWithDevice:device_];
    if (!scaler) {
        error = "MetalFX refused the configuration";
        return nullptr;
    }
    scaler.depthReversed = YES;
    return std::make_unique<MetalUpscaler>(scaler, d);
}

void MetalCommandList::upscale(TemporalUpscaler* u, const UpscaleParams& p) {
    id<MTLFXTemporalScaler> s = static_cast<MetalUpscaler*>(u)->scaler;
    s.colorTexture = dev_->texture(p.color);
    s.depthTexture = dev_->texture(p.depth);
    s.motionTexture = dev_->texture(p.motion);
    s.outputTexture = dev_->texture(p.output);
    s.jitterOffsetX = p.jitterX;
    s.jitterOffsetY = p.jitterY;
    s.motionVectorScaleX = p.motionScaleX;
    s.motionVectorScaleY = p.motionScaleY;
    s.reset = p.reset;
    [s encodeToCommandBuffer:cb_];
}

void MetalCommandList::generateMips(TextureHandle t) {
    id<MTLTexture> tex = dev_->texture(t);
    if (!tex || tex.mipmapLevelCount < 2) return;
    id<MTLBlitCommandEncoder> blit = [cb_ blitCommandEncoder];
    [blit generateMipmapsForTexture:tex];
    [blit endEncoding];
}

void MetalCommandList::setPipeline(PipelineHandle p) {
    const PipelineObj* obj = dev_->pipeline(p);
    if (!obj) return;
    [enc_ setRenderPipelineState:obj->state];
    if (obj->depth) [enc_ setDepthStencilState:obj->depth];
}

bool MetalCommandList::transient(const void* data, size_t size, __strong id<MTLBuffer>& buf, size_t& offset) {
    if (size > kArenaSize) {
        log::error("rhi", "{} bytes of transient data exceed the {} byte arena; split the upload", size, kArenaSize);
        return false;
    }
    Arena* a = arenas_.empty() ? nullptr : arenas_.back();
    size_t aligned = a ? (a->offset + 255) & ~size_t(255) : 0;
    if (!a || aligned + size > kArenaSize) {
        a = dev_->acquireArena();
        arenas_.push_back(a);
        aligned = 0;
    }
    memcpy((uint8_t*)a->buffer.contents + aligned, data, size);
    a->offset = aligned + size;
    buf = a->buffer;
    offset = aligned;
    return true;
}

void MetalCommandList::setData(uint32_t slot, const void* data, size_t size) {
    if (size <= kInlineBytesLimit) {
        [enc_ setVertexBytes:data length:size atIndex:slot];
        [enc_ setFragmentBytes:data length:size atIndex:slot];
        return;
    }
    id<MTLBuffer> buf;
    size_t offset;
    if (!transient(data, size, buf, offset)) return;
    [enc_ setVertexBuffer:buf offset:offset atIndex:slot];
    [enc_ setFragmentBuffer:buf offset:offset atIndex:slot];
}

void MetalCommandList::buildTlas(AccelHandle h, const TlasInstance* instances, uint32_t count) {
    AccelObj* obj = dev_->accel(h);
    if (!obj || !obj->top) return;
    int next = (obj->current + 1) % 3;
    AccelObj::Copy& c = obj->copies[next];
    // Bottom levels are referenced by index into an array given with the build.
    c.blas.clear();
    std::vector<MTLAccelerationStructureUserIDInstanceDescriptor> desc;
    desc.reserve(std::max<uint32_t>(count, 1));
    std::unordered_map<uint32_t, uint32_t> index;
    for (uint32_t i = 0; i < count; ++i) {
        const TlasInstance& in = instances[i];
        AccelObj* b = dev_->accel(in.blas);
        if (!b || b->top || !b->as) continue;
        auto [it, added] = index.try_emplace(in.blas.id, (uint32_t)c.blas.size());
        if (added) c.blas.push_back(b->as);
        MTLAccelerationStructureUserIDInstanceDescriptor d{};
        for (int col = 0; col < 4; ++col)
            d.transformationMatrix.columns[col] = MTLPackedFloat3Make(in.transform[0][col], in.transform[1][col], in.transform[2][col]);
        d.options = MTLAccelerationStructureInstanceOptionOpaque;
        d.mask = in.mask;
        d.intersectionFunctionTableOffset = 0;
        d.accelerationStructureIndex = it->second;
        d.userID = in.userId;
        desc.push_back(d);
    }
    if (desc.empty()) desc.push_back({}); // an empty level still has to exist to be bound
    id<MTLBuffer> buf;
    size_t offset;
    if (!transient(desc.data(), desc.size() * sizeof(desc[0]), buf, offset)) return;
    MTLInstanceAccelerationStructureDescriptor* td = [MTLInstanceAccelerationStructureDescriptor descriptor];
    NSMutableArray* list = [NSMutableArray arrayWithCapacity:c.blas.size()];
    for (auto& b : c.blas) [list addObject:b];
    td.instancedAccelerationStructures = list;
    td.instanceCount = c.blas.empty() ? 0 : desc.size();
    td.instanceDescriptorBuffer = buf;
    td.instanceDescriptorBufferOffset = offset;
    td.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    id<MTLDevice> device = dev_->mtl();
    MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:td];
    if (!c.as || c.as.size < sizes.accelerationStructureSize) {
        c.as = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize * 3 / 2 + 4096];
        c.as.label = @"tlas";
    }
    if (!c.scratch || c.scratch.length < sizes.buildScratchBufferSize)
        c.scratch = [device newBufferWithLength:std::max<NSUInteger>(sizes.buildScratchBufferSize * 3 / 2, 256)
                                        options:MTLResourceStorageModePrivate];
    if (!c.as || !c.scratch) {
        log::error("rhi", "top-level acceleration structure allocation failed ({} instances)", count);
        return;
    }
    id<MTLAccelerationStructureCommandEncoder> enc = [cb_ accelerationStructureCommandEncoder];
    [enc buildAccelerationStructure:c.as descriptor:td scratchBuffer:c.scratch scratchBufferOffset:0];
    [enc endEncoding];
    obj->current = next;
}

void MetalCommandList::refitBlas(const BlasRefit* refits, uint32_t count) {
    id<MTLAccelerationStructureCommandEncoder> enc = nil; // one encoder for the batch: each encoder costs a sync
    for (uint32_t i = 0; i < count; ++i) {
        const BlasRefit& r = refits[i];
        AccelObj* obj = dev_->accel(r.blas);
        if (!obj || obj->top || !obj->as || !obj->refitDesc || r.vertexCount != obj->vertexCount) continue;
        id<MTLBuffer> buf;
        size_t offset;
        if (!transient(r.positions, (size_t)r.vertexCount * 12, buf, offset)) continue;
        MTLAccelerationStructureTriangleGeometryDescriptor* g = obj->refitDesc.geometryDescriptors[0];
        g.vertexBuffer = buf;
        g.vertexBufferOffset = offset;
        if (!enc) enc = [cb_ accelerationStructureCommandEncoder];
        [enc refitAccelerationStructure:obj->as descriptor:obj->refitDesc destination:nil
                          scratchBuffer:obj->refitScratch scratchBufferOffset:0];
    }
    if (enc) [enc endEncoding];
}

void MetalCommandList::setAccel(uint32_t slot, AccelHandle h) {
    AccelObj* obj = dev_->accel(h);
    if (!obj || !obj->top || obj->current < 0) return;
    AccelObj::Copy& c = obj->copies[obj->current];
    [enc_ setFragmentAccelerationStructure:c.as atBufferIndex:slot];
    if (!c.blas.empty())
        [enc_ useResources:(const id<MTLResource>*)c.blas.data() count:c.blas.size() usage:MTLResourceUsageRead
                    stages:MTLRenderStageFragment];
}

void MetalCommandList::setBuffer(uint32_t slot, BufferHandle b, size_t offset) {
    id<MTLBuffer> buf = dev_->buffer(b);
    [enc_ setVertexBuffer:buf offset:offset atIndex:slot];
    [enc_ setFragmentBuffer:buf offset:offset atIndex:slot];
}

void MetalCommandList::setTexture(uint32_t slot, TextureHandle t) {
    [enc_ setFragmentTexture:dev_->texture(t) atIndex:slot];
}

void MetalCommandList::mark(const char* label) {
    if (!profiling_ || enc_) return;
    segments_.push_back({label, cb_});
    [cb_ commit];
    cb_ = [dev_->queue() commandBuffer];
}

void MetalCommandList::setVertexTexture(uint32_t slot, TextureHandle t) {
    [enc_ setVertexTexture:dev_->texture(t) atIndex:slot];
}

void MetalCommandList::setSampler(uint32_t slot, SamplerHandle s) {
    [enc_ setFragmentSamplerState:dev_->sampler(s) atIndex:slot];
}

void MetalCommandList::drawIndexed(BufferHandle indices, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex,
                                   uint32_t instanceCount) {
    [enc_ drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                     indexCount:indexCount
                      indexType:MTLIndexTypeUInt32
                    indexBuffer:dev_->buffer(indices)
              indexBufferOffset:(NSUInteger)firstIndex * 4
                  instanceCount:instanceCount
                     baseVertex:baseVertex
                   baseInstance:0];
}

} // namespace

std::unique_ptr<Device> createMetalDevice(SDL_Window* window) {
    return std::make_unique<MetalDevice>(window);
}

} // namespace kairn::rhi
