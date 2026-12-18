#pragma once
// Kairn RHI: the only graphics API engine code may use.
// Backends: Metal (engine/rhi/metal), Direct3D 12 (engine/rhi/d3d12, M8: not written yet).
//
// Design notes
// - Resources are small integer handles (0 = invalid) so they can map to bindless
//   descriptor indices later.
// - Transient per-draw data goes through CommandList::setData (backed by per-command-list
//   upload arenas), so callers never manage upload buffers for small data.
// - Shaders arrive as backend-native source produced by the Slang compiler.
// - Binding slots: buffers, textures and samplers each have their own index space and are
//   numbered in shader declaration order (Slang's default).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct SDL_Window;

namespace kairn::rhi {

enum class Format : uint8_t {
    Unknown,
    BGRA8_UNORM, RGBA8_UNORM, RGBA8_SRGB,
    R16_FLOAT, R32_FLOAT, RG16_FLOAT, RG11B10_FLOAT, RGBA16_FLOAT,
    D32_FLOAT,
    // Block-compressed, 4x4 pixels per block (DeviceInfo::bcTextures): BC1 RGB 8 bytes, BC3 RGBA 16, BC4 R 8, BC5 RG 16.
    BC1_UNORM, BC1_SRGB, BC3_UNORM, BC3_SRGB, BC4_UNORM, BC5_UNORM,
};
inline bool isBlockCompressed(Format f) { return f >= Format::BC1_UNORM && f <= Format::BC5_UNORM; }
inline uint32_t blockBytes(Format f) {
    return f == Format::BC1_UNORM || f == Format::BC1_SRGB || f == Format::BC4_UNORM ? 8 : 16;
}

struct TextureHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
struct PipelineHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
struct BufferHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
struct SamplerHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };
struct AccelHandle { uint32_t id = 0; explicit operator bool() const { return id != 0; } };

// Ray tracing (DeviceInfo::rayTracing). Shaders trace with inline ray queries (Slang RayQuery) from fragment
// stages; there are no ray tracing pipelines or shader tables.
// Bottom level: one opaque triangle mesh. Positions are float3 at `vertexStride`, indices 32-bit.
struct BlasDesc {
    BufferHandle vertices;
    uint32_t vertexStride = 12, vertexCount = 0;
    BufferHandle indices;
    uint32_t indexCount = 0;
    const char* label = nullptr;
    bool refittable = false; // can be refit to moved vertices (CommandList::refitBlas), e.g. animated characters
};
// Top level instance. `transform` is object to world, row-major 3x4 (rotation/scale | translation).
// Shaders read `userId` (CommittedInstanceID) and the primitive index within the bottom level.
// One refit: new float3 positions for a refittable bottom level (same count and order as at creation).
struct BlasRefit {
    AccelHandle blas;
    const float* positions = nullptr;
    uint32_t vertexCount = 0;
};
struct TlasInstance {
    float transform[3][4];
    AccelHandle blas;
    uint32_t userId = 0;
    uint32_t mask = 0xff;
};

struct TextureDesc {
    uint32_t width = 1, height = 1;
    uint32_t depth = 1;     // > 1: a 3D texture (Texture3D in shaders; no mips, not a render target)
    Format format = Format::BGRA8_UNORM;
    uint32_t mipLevels = 1; // 0 = full chain
    bool renderTarget = false;
    bool storage = false;   // writable from shaders / upscalers
    const char* label = nullptr;
};

struct BufferDesc {
    size_t size = 0;
    const void* data = nullptr; // optional initial contents
    const char* label = nullptr;
};

enum class Filter : uint8_t { Nearest, Linear };
enum class AddressMode : uint8_t { Repeat, Clamp, Mirror };
enum class CompareOp : uint8_t { Always, Greater, GreaterEqual, Less, LessEqual, Equal };

struct SamplerDesc {
    Filter filter = Filter::Linear;
    AddressMode address = AddressMode::Repeat;
    bool clampV = false;             // clamp V regardless of `address` (lat-long maps)
    uint32_t maxAnisotropy = 8;
    CompareOp compare = CompareOp::Always; // != Always: comparison sampler (shadow maps)
};
enum class CullMode : uint8_t { None, Back, Front };

struct GraphicsPipelineDesc {
    std::string source;          // backend-native shader source (MSL on Metal)
    std::string vertexEntry = "vsMain";
    std::string fragmentEntry = "fsMain"; // empty = no fragment stage (depth-only)
    Format colorFormat = Format::BGRA8_UNORM;    // Unknown = depth-only
    Format colorFormat1 = Format::Unknown;       // optional second color target (SV_Target1)
    Format colorFormat2 = Format::Unknown;       // optional third (SV_Target2); blending applies to target 0 only
    Format colorFormat3 = Format::Unknown;       // optional fourth (SV_Target3)
    Format depthFormat = Format::Unknown;
    CompareOp depthCompare = CompareOp::Greater; // reverse-Z
    bool depthWrite = true;
    // Constant: result = src * k + dst * (1 - k) on every channel, k from CommandList::setBlendColor.
    // Premultiplied: result = src + dst * (1 - src.a).
    enum class Blend : uint8_t { None, Alpha, Additive, Constant, Premultiplied } blend = Blend::None;
    std::string label;
};

struct RenderPassDesc {
    TextureHandle color;         // optional (depth-only pass)
    TextureHandle color1;        // optional second color target, cleared to 0
    TextureHandle color2, color3; // optional third and fourth, cleared to 0
    TextureHandle depth;         // optional
    bool clear = true;
    bool storeDepth = false;     // keep depth after the pass (to sample it later)
    bool loadExtra = false;      // keep what color1-3 hold instead of clearing them (drawing more into a finished pass's targets)
    float clearColor[4] = {0, 0, 0, 1};
    float clearDepth = 0.0f;     // reverse-Z: 0 = infinitely far
};

class CommandList {
public:
    virtual ~CommandList() = default;
    virtual void beginRenderPass(const RenderPassDesc& desc) = 0;
    virtual void endRenderPass() = 0;
    // Profiling (immediate lists begun with profile = true): names the GPU work since the previous mark.
    // Only between render passes. A no-op otherwise.
    virtual void mark(const char* label) { (void)label; }
    virtual void setPipeline(PipelineHandle p) = 0;
    virtual void setCullMode(CullMode m) = 0;           // front faces are counter-clockwise
    virtual void setViewport(float x, float y, float w, float h) = 0; // pixels, origin top-left
    // Clip drawing to a pixel rectangle (origin top-left), clamped to the pass target. w or h of 0 = whole target.
    virtual void setScissor(int x, int y, int w, int h) = 0;
    // Depth bias in reverse-Z: negative values push geometry away from the viewer.
    virtual void setDepthBias(float constant, float slope, float clamp) = 0;
    virtual void setWireframe(bool on) = 0;
    virtual void setBlendColor(float r, float g, float b, float a) { (void)r, (void)g, (void)b, (void)a; }
    // Bind transient data at buffer slot `slot` for both vertex and fragment stages.
    virtual void setData(uint32_t slot, const void* data, size_t size) = 0;
    virtual void setBuffer(uint32_t slot, BufferHandle b, size_t offset = 0) = 0;
    virtual void setTexture(uint32_t slot, TextureHandle t) = 0;   // fragment stage
    virtual void setVertexTexture(uint32_t slot, TextureHandle t) = 0; // vertex stage (e.g. terrain heights)
    virtual void setSampler(uint32_t slot, SamplerHandle s) = 0;   // fragment stage
    virtual void draw(uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0) = 0;
    // 32-bit indices. The vertex shader receives (index value + baseVertex) as its vertex id.
    virtual void drawIndexed(BufferHandle indices, uint32_t indexCount, uint32_t firstIndex = 0,
                             int32_t baseVertex = 0, uint32_t instanceCount = 1) = 0;
    // Rebuild mips 1..n from mip 0 (box filter). Only between render passes.
    virtual void generateMips(TextureHandle t) = 0;
    // Temporal upscale + anti-alias (MetalFX on Metal). Only between render passes.
    virtual void upscale(class TemporalUpscaler* u, const struct UpscaleParams& p) = 0;
    // (Re)build a top-level acceleration structure from instances. Only between render passes.
    virtual void buildTlas(AccelHandle tlas, const TlasInstance* instances, uint32_t count) {
        (void)tlas, (void)instances, (void)count;
    }
    // Move refittable bottom levels' vertices, all in one batch (keeps their topology: much cheaper than rebuilds).
    // Only between render passes, before the top level that uses them.
    virtual void refitBlas(const BlasRefit* refits, uint32_t count) { (void)refits, (void)count; }
    // Bind a top level for fragment-stage ray queries at buffer slot `slot` (its bottom levels become resident).
    virtual void setAccel(uint32_t slot, AccelHandle tlas) { (void)slot, (void)tlas; }
};

// Temporal upscaler: accumulates jittered low-resolution frames into a stable full-resolution image.
struct UpscalerDesc {
    uint32_t inputWidth = 0, inputHeight = 0, outputWidth = 0, outputHeight = 0;
    Format color = Format::RGBA16_FLOAT, depth = Format::D32_FLOAT, motion = Format::RG16_FLOAT,
           output = Format::RGBA16_FLOAT;
};
struct UpscaleParams {
    TextureHandle color, depth, motion, output; // output must be created with storage = true
    float jitterX = 0, jitterY = 0;             // sub-pixel camera jitter applied this frame, input pixels
    float motionScaleX = 1, motionScaleY = 1;   // converts motion texture values to input pixels
    bool reset = false;                         // drop history (camera cut, first frame)
};
class TemporalUpscaler {
public:
    virtual ~TemporalUpscaler() = default;
    virtual const UpscalerDesc& desc() const = 0;
};

struct DeviceInfo {
    std::string backend;  // "Metal"
    std::string gpuName;
    bool rayTracing = false;  // acceleration structures + ray queries in fragment shaders
    bool bcTextures = false;  // BC1-BC5 block-compressed textures can be sampled
    uint64_t recommendedMemoryBytes = 0;
};

class Device {
public:
    virtual ~Device() = default;

    virtual const DeviceInfo& info() const = 0;
    virtual const char* shaderTarget() const = 0; // Slang target name: "metal", "dxil", ...

    virtual TextureHandle createTexture(const TextureDesc& desc) = 0;
    virtual void destroyTexture(TextureHandle h) = 0;
    // Upload mip 0 (tightly packed if rowBytes == 0; 3D textures: every slice, one after another) and, if the
    // texture has mips, generate the rest.
    // Asynchronous: ordered before any later submitted GPU work.
    virtual void uploadTexture(TextureHandle h, const void* data, size_t rowBytes = 0) = 0;
    // Upload one mip level of a 2D texture as it is (tightly packed rows; block rows for compressed formats). Does not
    // generate other mips. Asynchronous like uploadTexture.
    virtual void uploadTextureLevel(TextureHandle h, uint32_t level, const void* data, size_t size) = 0;
    // GPU copy of one whole mip level between two textures of the same format and level size. Asynchronous, ordered
    // with uploads (texture streaming grows and shrinks textures with it).
    virtual void copyTextureLevel(TextureHandle src, uint32_t srcLevel, TextureHandle dst, uint32_t dstLevel) = 0;
    // Exchange what two handles refer to: anything holding `a` now uses b's texture (and the other way round).
    virtual void swapTextures(TextureHandle a, TextureHandle b) = 0;
    virtual BufferHandle createBuffer(const BufferDesc& desc) = 0;
    virtual void destroyBuffer(BufferHandle h) = 0;
    virtual SamplerHandle createSampler(const SamplerDesc& desc) = 0;
    // Returns 0 handle and fills `error` on failure.
    virtual PipelineHandle createPipeline(const GraphicsPipelineDesc& desc, std::string& error) = 0;
    virtual void destroyPipeline(PipelineHandle h) = 0;
    // nullptr if the GPU has no temporal upscaler; `error` says why.
    virtual std::unique_ptr<TemporalUpscaler> createUpscaler(const UpscalerDesc& d, std::string& error) = 0;
    // Ray tracing (only if info().rayTracing). The bottom level is built on the GPU, ordered before any later
    // submitted work; the vertex and index buffers may be destroyed afterwards. A top level is built by
    // CommandList::buildTlas. Both return 0 on failure.
    virtual AccelHandle createBlas(const BlasDesc& d) { (void)d; return {}; }
    virtual AccelHandle createTlas() { return {}; }
    virtual void destroyAccel(AccelHandle h) { (void)h; }
    // Allowed input/output scale range (0 if unsupported), e.g. 1..3 for MetalFX.
    virtual void upscalerScaleRange(float& minScale, float& maxScale) const = 0;

    // --- Window frame ---
    // Returns nullptr if no drawable is available (e.g. window minimized). Then skip the frame.
    virtual CommandList* beginFrame() = 0;
    virtual TextureHandle backbuffer() const = 0; // valid between beginFrame/endFrame
    virtual Format backbufferFormat() const = 0;
    virtual void endFrame() = 0;                  // submit + present
    virtual void resize(uint32_t pixelWidth, uint32_t pixelHeight) = 0;

    // --- Immediate work (tools, captures, loading) ---
    virtual CommandList* beginImmediate(bool profile = false) = 0;
    virtual void submitImmediateAndWait() = 0;
    // Per-mark GPU milliseconds of the last profiled immediate submission (work after the last mark is "other").
    virtual std::vector<std::pair<std::string, float>> lastImmediateProfile() const = 0;
    // Synchronous readback of a texture into tightly packed rows (4 bytes per pixel, texture's own channel order).
    virtual bool readTexture(TextureHandle h, std::vector<uint8_t>& out, uint32_t& w, uint32_t& h_) = 0;

    // Last measured GPU time of a window frame / of the last immediate submission, milliseconds.
    virtual float lastGpuMs() const = 0;
    virtual float lastImmediateGpuMs() const = 0;
    // Bytes currently allocated by buffers and textures created through this device.
    virtual uint64_t allocatedBytes() const = 0;
};

std::unique_ptr<Device> createMetalDevice(SDL_Window* window); // defined in rhi/metal (macOS)
// Defined in rhi/d3d12 (Windows). nullptr with `error` set if there is no usable GPU.
std::unique_ptr<Device> createD3D12Device(SDL_Window* window, std::string& error);

} // namespace kairn::rhi
