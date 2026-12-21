// Direct3D 12 backend for the Kairn RHI (Windows). This is the only file allowed to talk to Direct3D.
//
// How it maps the RHI (engine/rhi/rhi.h):
// - Shaders arrive as HLSL from the shader compiler (target "hlsl"): one block per entry point, each starting with
//   "//!entry <name> <stage>", registers already numbered like the RHI slots (shader_compiler.cpp prepareHlsl):
//   constant buffers bN, structured buffers tN space1, textures tN space0, samplers sN. Pipelines compile their two
//   blocks with DXC (dxcompiler.dll + dxil.dll from the Windows SDK, copied next to kairn.exe) and get a root
//   signature built from the registers they use: root CBVs / SRVs for buffers, one descriptor table for textures, one
//   for samplers, and a root constant (b0 space9) carrying the base vertex.
// - SV_VertexID: D3D leaves the base vertex out of it, Metal (and the RHI) put it in. The vertex block is patched to add
//   the root constant, and draws pass their first/base vertex through it instead of to Draw*.
// - Cull mode, fill mode and depth bias are part of a D3D12 pipeline state: each pipeline keeps a variant per
//   combination, made on first use.
// - Resource states: every texture rests in a shader-read state (the back buffer in PRESENT). Render passes, copies and
//   mip generation move what they touch out of it and back, so command lists recorded in any order agree. Buffers are
//   only read by the GPU and rely on implicit promotion from COMMON.
// - Uploads (textures, buffer contents, level copies) go to an upload command list that is submitted before any other
//   work, which keeps the RHI's "ordered before any later submitted GPU work" promise.
// - Destroyed resources are released once the GPU has finished every command list that was open when they died.
// Not here yet: ray tracing (DeviceInfo::rayTracing stays false; GI and reflections use their screen-space and probe
// paths) and a temporal upscaler (the renderer falls back to its own TAAU).
#include "rhi/rhi.h"
#include "core/log.h"

#include <SDL3/SDL.h>

#include <windows.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <regex>
#include <tuple>
#include <unordered_map>

namespace kairn::rhi {
namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kFramesInFlight = 3;
constexpr size_t kArenaSize = 4 * 1024 * 1024;
constexpr uint32_t kMaxBufferSlots = 32, kMaxTextureSlots = 64, kMaxSamplerSlots = 16;
constexpr uint32_t kSrvHeapSize = 65536;                      // one SRV per texture (not shader visible)
constexpr uint32_t kRtvRing = 1024, kDsvRing = 256;           // render target views live only while recording
constexpr uint32_t kFrameRing = 400000, kImmRing = 200000, kUploadRing = 16384; // shader-visible descriptor rings
constexpr uint32_t kSamplerHeapSize = 2048;                   // D3D12's limit for a shader-visible sampler heap
constexpr uint32_t kQueryCount = 512, kImmQueryBase = 8;      // timestamps: frames use 0..5, immediate lists 8..
constexpr D3D12_RESOURCE_STATES kShaderRead =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

std::string hresultText(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%08lX", (unsigned long)hr);
    return buf;
}

std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

DXGI_FORMAT toDxgi(Format f) {
    switch (f) {
    case Format::BGRA8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case Format::RGBA8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case Format::RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case Format::R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
    case Format::R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case Format::RG16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case Format::RG11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    case Format::RGBA16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case Format::D32_FLOAT: return DXGI_FORMAT_D32_FLOAT;
    case Format::BC1_UNORM: return DXGI_FORMAT_BC1_UNORM;
    case Format::BC1_SRGB: return DXGI_FORMAT_BC1_UNORM_SRGB;
    case Format::BC3_UNORM: return DXGI_FORMAT_BC3_UNORM;
    case Format::BC3_SRGB: return DXGI_FORMAT_BC3_UNORM_SRGB;
    case Format::BC4_UNORM: return DXGI_FORMAT_BC4_UNORM;
    case Format::BC5_UNORM: return DXGI_FORMAT_BC5_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
// Depth is created typeless so it can be both a depth target and sampled.
DXGI_FORMAT resourceFormat(Format f) { return f == Format::D32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : toDxgi(f); }
DXGI_FORMAT srvFormat(Format f) { return f == Format::D32_FLOAT ? DXGI_FORMAT_R32_FLOAT : toDxgi(f); }

uint32_t bytesPerPixel(Format f) {
    switch (f) {
    case Format::R16_FLOAT: return 2;
    case Format::RGBA16_FLOAT: return 8;
    default: return 4;
    }
}

D3D12_COMPARISON_FUNC toD3d(CompareOp op) {
    switch (op) {
    case CompareOp::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
    case CompareOp::Greater: return D3D12_COMPARISON_FUNC_GREATER;
    case CompareOp::GreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    case CompareOp::Less: return D3D12_COMPARISON_FUNC_LESS;
    case CompareOp::LessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case CompareOp::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
    }
    return D3D12_COMPARISON_FUNC_ALWAYS;
}

D3D12_TEXTURE_ADDRESS_MODE toD3d(AddressMode a) {
    switch (a) {
    case AddressMode::Repeat: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case AddressMode::Clamp: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case AddressMode::Mirror: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    }
    return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to,
                                  UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = sub;
    return b;
}

// A pipeline description with valid values everywhere (D3D12 validates blend and depth fields even when unused).
D3D12_GRAPHICS_PIPELINE_STATE_DESC defaultPipelineDesc() {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    for (auto& rt : d.BlendState.RenderTarget) {
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    D3D12_DEPTH_STENCILOP_DESC keep{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                    D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = keep;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc = {1, 0};
    return d;
}

// --- descriptor heaps ---

// A CPU-only heap with a free list (texture SRVs) or used as a ring (render target views: D3D12 reads those when the
// command is recorded, so a slot can be reused right after).
struct CpuHeap {
    ComPtr<ID3D12DescriptorHeap> heap;
    uint32_t inc = 0, size = 0, next = 0;
    std::vector<uint32_t> freeList;
    bool init(ID3D12Device* d, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t n) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{type, n, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        inc = d->GetDescriptorHandleIncrementSize(type);
        size = n;
        return true;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(uint32_t i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * inc;
        return h;
    }
    uint32_t alloc() {
        if (!freeList.empty()) {
            uint32_t i = freeList.back();
            freeList.pop_back();
            return i;
        }
        return next < size ? next++ : UINT32_MAX;
    }
    void release(uint32_t i) {
        if (i != UINT32_MAX) freeList.push_back(i);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE ring() { return cpu(next++ % size); }
};

// A range of the shader-visible heap used by one command list. Submissions are sequential per list, so space is
// reclaimed in order as their fences complete.
struct GpuRing {
    uint32_t base = 0, size = 0;
    uint64_t head = 0, tail = 0;
    std::deque<std::pair<uint64_t, uint64_t>> marks; // (fence, head at submission)
    void reclaim(uint64_t completed) {
        while (!marks.empty() && marks.front().first <= completed) {
            tail = marks.front().second;
            marks.pop_front();
        }
    }
};

// Bump allocator over one persistently mapped upload buffer. Owned by a command list until its GPU work completes.
struct Arena {
    ComPtr<ID3D12Resource> buffer;
    uint8_t* cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    size_t offset = 0;
};

struct TexObj {
    ComPtr<ID3D12Resource> res;
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0, depth = 1, mips = 1;
    D3D12_RESOURCE_STATES rest = kShaderRead;
    uint32_t srv = UINT32_MAX; // CPU SRV heap index
    uint64_t bytes = 0;
};

struct BufObj {
    ComPtr<ID3D12Resource> res;
    uint64_t size = 0;
};

// One HLSL register a pipeline's shaders use.
struct Decl {
    char cls = 't'; // b, t, s
    uint32_t reg = 0, space = 0;
    int dim = 2;    // textures: 2 = Texture2D, 3 = Texture3D, 4 = TextureCube
};

struct PipelineObj {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<IDxcBlob> vs, ps;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{}; // cull, fill and depth bias are filled in per variant
    struct Buf { uint32_t slot, param; bool cbv; };
    std::vector<Buf> buffers;
    std::vector<std::pair<uint32_t, int>> textures; // (slot, dim) in table order
    std::vector<uint32_t> samplers;                 // slots in table order
    int textureParam = -1, samplerParam = -1;
    std::map<std::tuple<int, bool, float, float, float>, ComPtr<ID3D12PipelineState>> variants;
    std::string label;
};

template <class T>
uint32_t poolAlloc(std::vector<T>& pool, std::vector<uint32_t>& freeList, T&& obj) {
    if (!freeList.empty()) {
        uint32_t id = freeList.back();
        freeList.pop_back();
        pool[id] = std::move(obj);
        return id;
    }
    pool.push_back(std::move(obj));
    return (uint32_t)pool.size() - 1;
}

class D3D12Device;

class D3D12CommandList final : public CommandList {
public:
    D3D12CommandList(D3D12Device* dev, GpuRing* ring) : dev_(dev), ring_(ring) {}
    bool create(ID3D12Device* d, ID3D12CommandAllocator* alloc);
    void begin(ID3D12CommandAllocator* alloc, bool profile, uint32_t queryBase);
    ID3D12GraphicsCommandList* list() const { return cl_.Get(); }
    std::vector<Arena*> takeArenas() { return std::move(arenas_); }

    void beginRenderPass(const RenderPassDesc& desc) override;
    void endRenderPass() override;
    void mark(const char* label) override;
    void setPipeline(PipelineHandle p) override;
    void setCullMode(CullMode m) override { cull_ = m; }
    void setViewport(float x, float y, float w, float h) override {
        D3D12_VIEWPORT v{x, y, w, h, 0.0f, 1.0f};
        cl_->RSSetViewports(1, &v);
    }
    void setScissor(int x, int y, int w, int h) override {
        int x0 = std::clamp(x, 0, (int)passW_), y0 = std::clamp(y, 0, (int)passH_);
        int x1 = w > 0 ? std::clamp(x + w, x0, (int)passW_) : (int)passW_;
        int y1 = h > 0 ? std::clamp(y + h, y0, (int)passH_) : (int)passH_;
        D3D12_RECT r{x0, y0, x1, y1};
        cl_->RSSetScissorRects(1, &r);
    }
    void setDepthBias(float constant, float slope, float clamp) override {
        bias_[0] = constant;
        bias_[1] = slope;
        bias_[2] = clamp;
    }
    void setWireframe(bool on) override { wire_ = on; }
    void setBlendColor(float r, float g, float b, float a) override {
        float c[4] = {r, g, b, a};
        cl_->OMSetBlendFactor(c);
    }
    void setData(uint32_t slot, const void* data, size_t size) override;
    void setBuffer(uint32_t slot, BufferHandle b, size_t offset) override;
    void setTexture(uint32_t slot, TextureHandle t) override {
        if (slot < kMaxTextureSlots && tex_[slot] != t.id) tex_[slot] = t.id, texDirty_ = true;
    }
    void setVertexTexture(uint32_t slot, TextureHandle t) override {
        if (slot < kMaxTextureSlots && vtex_[slot] != t.id) vtex_[slot] = t.id, texDirty_ = true;
    }
    void setSampler(uint32_t slot, SamplerHandle s) override {
        if (slot < kMaxSamplerSlots && samp_[slot] != s.id) samp_[slot] = s.id, sampDirty_ = true;
    }
    void draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex) override {
        if (!flush((int32_t)firstVertex)) return;
        cl_->DrawInstanced(vertexCount, instanceCount, 0, 0);
    }
    void drawIndexed(BufferHandle indices, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex,
                     uint32_t instanceCount) override;
    void generateMips(TextureHandle t) override;
    void upscale(TemporalUpscaler*, const UpscaleParams&) override {} // no upscaler on D3D12 yet (createUpscaler)

    // State the device's own commands (mip generation) clobbered.
    void forgetBoundState() {
        boundPso_ = nullptr;
        boundRoot_ = nullptr;
        bufDirty_ = texDirty_ = sampDirty_ = true;
    }
    // Copy into this list's upload arena (alive until the GPU finishes it). 256-byte aligned (constant buffers).
    bool transient(const void* data, size_t size, D3D12_GPU_VIRTUAL_ADDRESS& va);

    // Profiling: timestamp labels written by mark(); count of timestamps used.
    std::vector<std::string> marks_;
    uint32_t queryBase_ = 0, queryNext_ = 0;
    bool profiling_ = false;

private:
    bool flush(int32_t baseVertex);

    D3D12Device* dev_;
    GpuRing* ring_;
    ComPtr<ID3D12GraphicsCommandList> cl_;
    std::vector<Arena*> arenas_;

    const PipelineObj* pipe_ = nullptr;
    ID3D12RootSignature* boundRoot_ = nullptr;
    ID3D12PipelineState* boundPso_ = nullptr;
    CullMode cull_ = CullMode::None;
    bool wire_ = false;
    float bias_[3] = {0, 0, 0};
    D3D12_GPU_VIRTUAL_ADDRESS bufs_[kMaxBufferSlots]{};
    uint32_t tex_[kMaxTextureSlots]{}, vtex_[kMaxTextureSlots]{}, samp_[kMaxSamplerSlots]{};
    bool bufDirty_ = true, texDirty_ = true, sampDirty_ = true;
    std::vector<uint32_t> lastTable_;
    D3D12_GPU_DESCRIPTOR_HANDLE lastTableGpu_{};
    uint32_t boundIndices_ = 0;

    uint32_t passW_ = 0, passH_ = 0;
    std::vector<std::pair<uint32_t, D3D12_RESOURCE_STATES>> passTargets_; // (texture id, state during the pass)
};

class D3D12Device final : public Device {
public:
    D3D12Device() : frameCmd_(this, &frameRing_), immCmd_(this, &immRing_) {}
    ~D3D12Device() override;
    bool init(SDL_Window* window, std::string& error);

    const DeviceInfo& info() const override { return info_; }
    const char* shaderTarget() const override { return "hlsl"; }

    TextureHandle createTexture(const TextureDesc& desc) override;
    void destroyTexture(TextureHandle h) override;
    void uploadTexture(TextureHandle h, const void* data, size_t rowBytes) override;
    void uploadTextureLevel(TextureHandle h, uint32_t level, const void* data, size_t size) override;
    void copyTextureLevel(TextureHandle src, uint32_t srcLevel, TextureHandle dst, uint32_t dstLevel) override;
    void swapTextures(TextureHandle a, TextureHandle b) override {
        if (a.id < 2 || b.id < 2 || a.id >= textures_.size() || b.id >= textures_.size()) return;
        std::swap(textures_[a.id], textures_[b.id]);
    }
    BufferHandle createBuffer(const BufferDesc& desc) override;
    void destroyBuffer(BufferHandle h) override;
    SamplerHandle createSampler(const SamplerDesc& desc) override;
    PipelineHandle createPipeline(const GraphicsPipelineDesc& desc, std::string& error) override;
    void destroyPipeline(PipelineHandle h) override {
        if (h.id == 0 || h.id >= pipelines_.size() || !pipelines_[h.id]) return;
        retire(std::move(pipelines_[h.id]));
        freePipelines_.push_back(h.id);
    }
    std::unique_ptr<TemporalUpscaler> createUpscaler(const UpscalerDesc&, std::string& error) override {
        error = "no temporal upscaler on Direct3D 12 yet";
        return nullptr;
    }
    void upscalerScaleRange(float& lo, float& hi) const override { lo = hi = 0; }

    CommandList* beginFrame() override;
    TextureHandle backbuffer() const override { return TextureHandle{1}; }
    Format backbufferFormat() const override { return Format::BGRA8_UNORM; }
    void endFrame() override;
    void resize(uint32_t w, uint32_t h) override;

    CommandList* beginImmediate(bool profile) override;
    void submitImmediateAndWait() override;
    std::vector<std::pair<std::string, float>> lastImmediateProfile() const override { return immProfile_; }
    bool readTexture(TextureHandle h, std::vector<uint8_t>& out, uint32_t& w, uint32_t& h_) override;

    float lastGpuMs() const override { return gpuMs_; }
    float lastImmediateGpuMs() const override { return immGpuMs_; }
    uint64_t allocatedBytes() const override { return allocated_; }

    // --- used by D3D12CommandList ---
    ID3D12Device* dev() const { return device_.Get(); }
    TexObj* texture(uint32_t id) { return id && id < textures_.size() && textures_[id].res ? &textures_[id] : nullptr; }
    BufObj* buffer(uint32_t id) { return id && id < buffers_.size() && buffers_[id].res ? &buffers_[id] : nullptr; }
    const PipelineObj* pipeline(uint32_t id) const {
        return id && id < pipelines_.size() ? pipelines_[id].get() : nullptr;
    }
    ID3D12PipelineState* variant(const PipelineObj& p, CullMode cull, bool wire, const float bias[3]);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvSlot() { return rtvHeap_.ring(); }
    D3D12_CPU_DESCRIPTOR_HANDLE dsvSlot() { return dsvHeap_.ring(); }
    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu(uint32_t index) const { return srvHeap_.cpu(index); }
    D3D12_CPU_DESCRIPTOR_HANDLE nullSrv(int dim) const { return srvHeap_.cpu(dim == 3 ? null3d_ : dim == 4 ? nullCube_ : null2d_); }
    uint32_t ringAlloc(GpuRing& ring, uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE viewCpu(uint32_t i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = viewHeap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * viewInc_;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE viewGpu(uint32_t i) const {
        D3D12_GPU_DESCRIPTOR_HANDLE h = viewHeap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += (UINT64)i * viewInc_;
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE samplerTable(const std::vector<uint32_t>& ids);
    void setHeaps(ID3D12GraphicsCommandList* cl) {
        ID3D12DescriptorHeap* heaps[2] = {viewHeap_.Get(), samplerHeap_.Get()};
        cl->SetDescriptorHeaps(2, heaps);
    }
    D3D12_GPU_VIRTUAL_ADDRESS zeroBuffer() const { return zero_->GetGPUVirtualAddress(); }
    Arena* acquireArena();
    void recordMips(ID3D12GraphicsCommandList* cl, GpuRing& ring, TexObj& t);
    ID3D12QueryHeap* queries() const { return queryHeap_.Get(); }

private:
    bool compile(const std::string& source, const std::string& entry, const wchar_t* profile, ComPtr<IDxcBlob>& out,
                 std::string& error);
    ID3D12RootSignature* rootSignature(const std::vector<Decl>& decls, PipelineObj& p, std::string& error);
    ID3D12PipelineState* mipPipeline(DXGI_FORMAT f);
    ID3D12GraphicsCommandList* uploadList(); // caller holds uploadMutex_
    void flushUploadsLocked();
    void flushUploads() {
        std::lock_guard lock(uploadMutex_);
        flushUploadsLocked();
    }
    ComPtr<ID3D12Resource> stagingBuffer(size_t size, uint8_t*& cpu);
    void uploadSubresource(TexObj& t, uint32_t sub, uint32_t w, uint32_t h, uint32_t d, const void* data,
                           size_t rowBytes, size_t rowsPerSlice);
    uint64_t submit(D3D12CommandList& cmd, bool openListClosing);
    uint64_t signal() {
        queue_->Signal(fence_.Get(), ++fenceValue_);
        return fenceValue_;
    }
    void wait(uint64_t value);
    void waitIdle() {
        flushUploads();
        wait(signal());
    }
    void reclaim();
    template <class T> void retire(T&& obj) {
        if (openLists_ == 0) {
            flushUploads();
            retired_.push_back({fenceValue_, Retired{std::forward<T>(obj)}});
        } else {
            untagged_.push_back(Retired{std::forward<T>(obj)});
        }
    }
    void createBackbuffers();
    void checkRemoved(HRESULT hr, const char* what);

    struct Retired {
        Retired(ComPtr<ID3D12Resource> r) : res(std::move(r)) {}
        Retired(std::unique_ptr<PipelineObj> p) : pipe(std::move(p)) {}
        Retired(uint32_t srvIndex) : srv(srvIndex) {}
        Retired(Arena* a) : arena(a) {}
        ComPtr<ID3D12Resource> res;
        std::unique_ptr<PipelineObj> pipe;
        uint32_t srv = UINT32_MAX;
        Arena* arena = nullptr;
    };

    HWND hwnd_ = nullptr;
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12Resource> backbuffers_[kFramesInFlight];
    uint32_t width_ = 0, height_ = 0;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t fenceValue_ = 0;
    DeviceInfo info_;
    bool removedLogged_ = false;

    CpuHeap srvHeap_, rtvHeap_, dsvHeap_;
    uint32_t null2d_ = 0, null3d_ = 0, nullCube_ = 0;
    ComPtr<ID3D12DescriptorHeap> viewHeap_, samplerHeap_;
    uint32_t viewInc_ = 0, samplerInc_ = 0, samplerNext_ = 0;
    std::map<std::vector<uint32_t>, D3D12_GPU_DESCRIPTOR_HANDLE> samplerTables_;
    GpuRing frameRing_, immRing_, uploadRing_;
    ComPtr<ID3D12Resource> zero_; // 64 KB of zeros: unbound buffer slots

    HMODULE dxcModule_ = nullptr;
    ComPtr<IDxcUtils> dxcUtils_;
    ComPtr<IDxcCompiler3> dxc_;
    std::unordered_map<std::string, ComPtr<ID3D12RootSignature>> roots_;
    ComPtr<ID3D12RootSignature> mipRoot_;
    ComPtr<IDxcBlob> mipVs_, mipPs_;
    std::unordered_map<int, ComPtr<ID3D12PipelineState>> mipPsos_;

    std::vector<TexObj> textures_;
    std::vector<uint32_t> freeTextures_;
    std::vector<BufObj> buffers_;
    std::vector<uint32_t> freeBuffers_;
    std::vector<D3D12_SAMPLER_DESC> samplers_;
    std::vector<std::unique_ptr<PipelineObj>> pipelines_;
    std::vector<uint32_t> freePipelines_;
    std::atomic<uint64_t> allocated_{0};

    D3D12CommandList frameCmd_, immCmd_;
    ComPtr<ID3D12CommandAllocator> frameAlloc_[kFramesInFlight], immAlloc_;
    uint64_t frameFence_[kFramesInFlight]{};
    uint64_t frameCount_ = 0;
    int openLists_ = 0;
    bool frameOpen_ = false;

    std::mutex uploadMutex_;
    ComPtr<ID3D12GraphicsCommandList> uploadCl_;
    ComPtr<ID3D12CommandAllocator> uploadAlloc_;
    std::deque<std::pair<uint64_t, ComPtr<ID3D12CommandAllocator>>> uploadAllocs_; // (fence, allocator) in flight
    std::vector<ComPtr<ID3D12Resource>> uploadStaging_;
    size_t uploadBytes_ = 0;
    bool uploadOpen_ = false;

    std::vector<Arena*> freeArenas_;
    std::deque<std::pair<uint64_t, Retired>> retired_;
    std::vector<Retired> untagged_;

    ComPtr<ID3D12QueryHeap> queryHeap_;
    ComPtr<ID3D12Resource> queryReadback_;
    double tickMs_ = 0;
    bool frameTimed_[kFramesInFlight]{};
    float gpuMs_ = 0, immGpuMs_ = 0;
    std::vector<std::pair<std::string, float>> immProfile_;
};

// --- device setup ---

bool D3D12Device::init(SDL_Window* window, std::string& error) {
    hwnd_ = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!hwnd_) {
        error = "the window has no Win32 handle";
        return false;
    }
    bool debug = SDL_getenv("KAIRN_D3D12_DEBUG") != nullptr;
    if (debug) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            log::info("rhi", "Direct3D 12 debug layer on (KAIRN_D3D12_DEBUG)");
        } else {
            log::warn("rhi", "KAIRN_D3D12_DEBUG is set but the debug layer is not installed (Graphics Tools feature)");
        }
    }
    if (FAILED(CreateDXGIFactory2(debug ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS(&factory_))) &&
        FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) {
        error = "CreateDXGIFactory2 failed";
        return false;
    }
    // The fastest GPU that does feature level 12.0, else WARP (software; also KAIRN_D3D12_WARP=1).
    bool warp = SDL_getenv("KAIRN_D3D12_WARP") != nullptr;
    for (UINT i = 0; !warp && !device_; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (FAILED(factory_->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a))))
            break; // DXGI_ERROR_NOT_FOUND: no more adapters
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)))) adapter_ = a;
    }
    if (!device_) {
        if (!warp) log::warn("rhi", "no Direct3D 12 GPU found; using WARP (software rendering, slow)");
        if (FAILED(factory_->EnumWarpAdapter(IID_PPV_ARGS(&adapter_))) ||
            FAILED(D3D12CreateDevice(adapter_.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)))) {
            error = "no GPU supports Direct3D 12 feature level 12.0 and WARP failed (update the graphics driver)";
            return false;
        }
    }
    DXGI_ADAPTER_DESC1 ad;
    adapter_->GetDesc1(&ad);
    info_.backend = "Direct3D 12";
    info_.gpuName = narrow(ad.Description);
    info_.bcTextures = true; // every D3D12 GPU samples BC1-BC5
    info_.rayTracing = false;
    info_.recommendedMemoryBytes = ad.DedicatedVideoMemory ? ad.DedicatedVideoMemory : ad.SharedSystemMemory;

    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_0};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
        error = "the GPU driver does not support shader model 6.0 (update the graphics driver)";
        return false;
    }

    if (debug) {
        ComPtr<ID3D12InfoQueue1> q;
        DWORD cookie = 0;
        if (SUCCEEDED(device_.As(&q)))
            q->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void*) {
                    // Clear values that differ from the (unset) optimized clear value are only a performance note.
                    if (id == D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE ||
                        id == D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE)
                        return;
                    if (sev <= D3D12_MESSAGE_SEVERITY_ERROR) log::error("d3d12", "{}", text);
                    else if (sev == D3D12_MESSAGE_SEVERITY_WARNING) log::warn("d3d12", "{}", text);
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
    }

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_))) ||
        FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        error = "could not create the command queue";
        return false;
    }
    fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // Shader compiler: DXC turns the HLSL into DXIL; dxil.dll next to it signs the result.
    dxcModule_ = LoadLibraryW(L"dxcompiler.dll");
    auto create = dxcModule_ ? (DxcCreateInstanceProc)GetProcAddress(dxcModule_, "DxcCreateInstance") : nullptr;
    if (!create || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&dxcUtils_))) ||
        FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc_)))) {
        error = "dxcompiler.dll is missing or broken (hint: it and dxil.dll come from the Windows SDK and belong next "
                "to kairn.exe; the build copies them)";
        return false;
    }

    // Descriptor heaps.
    if (!srvHeap_.init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvHeapSize) ||
        !rtvHeap_.init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvRing) ||
        !dsvHeap_.init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvRing)) {
        error = "could not create descriptor heaps";
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC vh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFrameRing + kImmRing + kUploadRing,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&vh, IID_PPV_ARGS(&viewHeap_))) ||
        FAILED(device_->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&samplerHeap_)))) {
        error = "could not create shader-visible descriptor heaps";
        return false;
    }
    viewInc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    samplerInc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    frameRing_ = {0, kFrameRing};
    immRing_ = {kFrameRing, kImmRing};
    uploadRing_ = {kFrameRing + kImmRing, kUploadRing};

    // Null views: unbound texture slots read zeros.
    auto nullView = [&](D3D12_SRV_DIMENSION dim) {
        uint32_t i = srvHeap_.alloc();
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.ViewDimension = dim;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (dim == D3D12_SRV_DIMENSION_TEXTURE2D) d.Texture2D.MipLevels = 1;
        if (dim == D3D12_SRV_DIMENSION_TEXTURE3D) d.Texture3D.MipLevels = 1;
        if (dim == D3D12_SRV_DIMENSION_TEXTURECUBE) d.TextureCube.MipLevels = 1;
        device_->CreateShaderResourceView(nullptr, &d, srvHeap_.cpu(i));
        return i;
    };
    null2d_ = nullView(D3D12_SRV_DIMENSION_TEXTURE2D);
    null3d_ = nullView(D3D12_SRV_DIMENSION_TEXTURE3D);
    nullCube_ = nullView(D3D12_SRV_DIMENSION_TEXTURECUBE);

    D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC zd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &zd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_PPV_ARGS(&zero_));

    // Timestamps.
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kQueryCount, 0};
    D3D12_HEAP_PROPERTIES readHeap{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = zd;
    rd.Width = kQueryCount * 8;
    UINT64 freq = 0;
    if (SUCCEEDED(device_->CreateQueryHeap(&qh, IID_PPV_ARGS(&queryHeap_))) &&
        SUCCEEDED(device_->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&queryReadback_))) &&
        SUCCEEDED(queue_->GetTimestampFrequency(&freq)) && freq)
        tickMs_ = 1000.0 / (double)freq;

    // Command lists.
    for (auto& a : frameAlloc_)
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) {
            error = "could not create command allocators";
            return false;
        }
    if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&immAlloc_))) ||
        FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&uploadAlloc_))) ||
        !frameCmd_.create(device_.Get(), frameAlloc_[0].Get()) || !immCmd_.create(device_.Get(), immAlloc_.Get()) ||
        FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, uploadAlloc_.Get(), nullptr,
                                          IID_PPV_ARGS(&uploadCl_)))) {
        error = "could not create command lists";
        return false;
    }
    uploadCl_->Close();

    // Mip generation: a fullscreen triangle that samples the level above with a bilinear (2x2 box) filter.
    static const char* kMipShader = R"(
Texture2D src : register(t0);
SamplerState linearClamp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vsMip(uint id : SV_VertexID) {
    V o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = p;
    return o;
}
float4 fsMip(V i) : SV_Target { return src.SampleLevel(linearClamp, i.uv, 0); }
)";
    if (!compile(kMipShader, "vsMip", L"vs_6_0", mipVs_, error) ||
        !compile(kMipShader, "fsMip", L"ps_6_0", mipPs_, error))
        return false;
    {
        D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0,
                                      D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
        D3D12_ROOT_PARAMETER1 param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {1, &range};
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.MaxAnisotropy = 1;
        ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1 = {1, &param, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeVersionedRootSignature(&rs, &blob, &err)) ||
            FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                IID_PPV_ARGS(&mipRoot_)))) {
            error = "could not create the mip generation root signature";
            return false;
        }
    }

    // Window and swap chain.
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width_ = (uint32_t)std::max(w, 1);
    height_ = (uint32_t)std::max(h, 1);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = width_;
    sd.Height = height_;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc = {1, 0};
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFramesInFlight;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd_, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr) || FAILED(sc1.As(&swap_))) {
        error = "could not create the swap chain (" + hresultText(hr) + ")";
        return false;
    }
    factory_->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER); // SDL handles fullscreen
    textures_.emplace_back(); // 0 = invalid
    textures_.emplace_back(); // 1 = current back buffer
    textures_[1].rest = D3D12_RESOURCE_STATE_PRESENT;
    textures_[1].format = Format::BGRA8_UNORM;
    createBackbuffers();
    buffers_.emplace_back();
    pipelines_.emplace_back();
    samplers_.emplace_back();
    return true;
}

D3D12Device::~D3D12Device() {
    if (!queue_ || !fence_) return; // setup failed early: nothing was submitted
    waitIdle();
    reclaim();
    for (Arena* a : freeArenas_) delete a;
    if (fenceEvent_) CloseHandle(fenceEvent_);
    // dxcompiler.dll stays loaded: the COM objects above release into it as members are destroyed.
}

void D3D12Device::createBackbuffers() {
    for (uint32_t i = 0; i < kFramesInFlight; ++i) swap_->GetBuffer(i, IID_PPV_ARGS(&backbuffers_[i]));
    textures_[1].width = width_;
    textures_[1].height = height_;
}

void D3D12Device::checkRemoved(HRESULT hr, const char* what) {
    if (SUCCEEDED(hr) || removedLogged_) return;
    removedLogged_ = true;
    HRESULT reason = device_->GetDeviceRemovedReason();
    log::error("rhi", "{} failed ({}); device removed reason {} (hint: run with KAIRN_D3D12_DEBUG=1 to see why)",
               what, hresultText(hr), hresultText(reason));
}

void D3D12Device::wait(uint64_t value) {
    if (fence_->GetCompletedValue() >= value) return;
    fence_->SetEventOnCompletion(value, fenceEvent_);
    // Say so when the GPU takes far longer than a frame: a hang shows in the log instead of as a silent stall.
    for (int s = 5; WaitForSingleObject(fenceEvent_, 5000) == WAIT_TIMEOUT; s += 5)
        log::warn("rhi", "still waiting for the GPU after {} s (fence {}, reached {}; hint: KAIRN_D3D12_DEBUG=1)", s,
                  value, fence_->GetCompletedValue());
}

void D3D12Device::reclaim() {
    uint64_t done = fence_->GetCompletedValue();
    while (!retired_.empty() && retired_.front().first <= done) {
        Retired& r = retired_.front().second;
        if (r.srv != UINT32_MAX) srvHeap_.release(r.srv);
        if (r.arena) {
            r.arena->offset = 0;
            freeArenas_.push_back(r.arena);
        }
        retired_.pop_front();
    }
    frameRing_.reclaim(done);
    immRing_.reclaim(done);
    uploadRing_.reclaim(done);
}

uint32_t D3D12Device::ringAlloc(GpuRing& ring, uint32_t n) {
    if (n > ring.size) n = ring.size;
    uint64_t pos = ring.head % ring.size;
    if (pos + n > ring.size) ring.head += ring.size - pos; // don't split a table across the wrap
    while (ring.head + n - ring.tail > ring.size) {
        if (ring.marks.empty()) {
            // One command list used the whole ring: overwrite the oldest (wrong pictures, not a crash).
            log::warn("rhi", "descriptor ring of {} full within one command list", ring.size);
            ring.tail = ring.head + n - ring.size;
            break;
        }
        wait(ring.marks.front().first);
        ring.reclaim(fence_->GetCompletedValue());
    }
    uint32_t at = ring.base + (uint32_t)(ring.head % ring.size);
    ring.head += n;
    return at;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Device::samplerTable(const std::vector<uint32_t>& ids) {
    auto it = samplerTables_.find(ids);
    if (it != samplerTables_.end()) return it->second;
    if (samplerNext_ + ids.size() > kSamplerHeapSize) {
        // Only a handful of sampler combinations exist; running out means something keeps making new samplers.
        log::error("rhi", "sampler tables exceed {} descriptors; reusing the heap", kSamplerHeapSize);
        waitIdle();
        samplerTables_.clear();
        samplerNext_ = 0;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = samplerHeap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = samplerHeap_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)samplerNext_ * samplerInc_;
    gpu.ptr += (UINT64)samplerNext_ * samplerInc_;
    for (size_t i = 0; i < ids.size(); ++i) {
        D3D12_SAMPLER_DESC d = ids[i] && ids[i] < samplers_.size() ? samplers_[ids[i]] : samplers_.size() > 1 ? samplers_[1] : D3D12_SAMPLER_DESC{};
        if (!d.Filter && !d.AddressU) { // nothing bound yet and no sampler exists: a plain linear clamp
            d.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            d.MaxLOD = D3D12_FLOAT32_MAX;
            d.MaxAnisotropy = 1;
            d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE c = cpu;
        c.ptr += i * samplerInc_;
        device_->CreateSampler(&d, c);
    }
    samplerNext_ += (uint32_t)ids.size();
    samplerTables_[ids] = gpu;
    return gpu;
}

Arena* D3D12Device::acquireArena() {
    if (!freeArenas_.empty()) {
        Arena* a = freeArenas_.back();
        freeArenas_.pop_back();
        a->offset = 0;
        return a;
    }
    auto* a = new Arena;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kArenaSize, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                          D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&a->buffer)))) {
        delete a;
        return nullptr;
    }
    D3D12_RANGE none{0, 0};
    a->buffer->Map(0, &none, (void**)&a->cpu);
    a->gpu = a->buffer->GetGPUVirtualAddress();
    return a;
}

ComPtr<ID3D12Resource> D3D12Device::stagingBuffer(size_t size, uint8_t*& cpu) {
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, std::max<size_t>(size, 256), 1, 1, 1,
                          DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    cpu = nullptr;
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    D3D12_RANGE none{0, 0};
    r->Map(0, &none, (void**)&cpu);
    return r;
}

// --- uploads ---

ID3D12GraphicsCommandList* D3D12Device::uploadList() {
    if (!uploadOpen_) {
        ComPtr<ID3D12CommandAllocator> alloc;
        if (!uploadAllocs_.empty() && fence_->GetCompletedValue() >= uploadAllocs_.front().first) {
            alloc = std::move(uploadAllocs_.front().second);
            uploadAllocs_.pop_front();
            alloc->Reset();
        } else {
            device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        }
        uploadAlloc_ = alloc;
        uploadCl_->Reset(uploadAlloc_.Get(), nullptr);
        setHeaps(uploadCl_.Get());
        uploadOpen_ = true;
    }
    return uploadCl_.Get();
}

void D3D12Device::flushUploadsLocked() {
    if (!uploadOpen_) return;
    uploadCl_->Close();
    ID3D12CommandList* lists[] = {uploadCl_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    uint64_t v = signal();
    uploadAllocs_.push_back({v, std::move(uploadAlloc_)});
    for (auto& s : uploadStaging_) retired_.push_back({v, Retired{std::move(s)}});
    uploadStaging_.clear();
    uploadBytes_ = 0;
    uploadRing_.marks.push_back({v, uploadRing_.head});
    uploadOpen_ = false;
}

void D3D12Device::uploadSubresource(TexObj& t, uint32_t sub, uint32_t w, uint32_t h, uint32_t d, const void* data,
                                    size_t rowBytes, size_t rowsPerSlice) {
    D3D12_RESOURCE_DESC rd = t.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    device_->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &rowSize, &total);
    (void)w, (void)h;
    uint8_t* cpu = nullptr;
    ComPtr<ID3D12Resource> staging = stagingBuffer((size_t)total, cpu);
    if (!staging || !cpu) {
        log::error("rhi", "texture upload: staging allocation of {} bytes failed", total);
        return;
    }
    const uint8_t* src = (const uint8_t*)data;
    size_t copy = std::min<size_t>((size_t)rowSize, rowBytes);
    for (uint32_t z = 0; z < d; ++z)
        for (UINT r = 0; r < rows && r < rowsPerSlice; ++r)
            memcpy(cpu + (size_t)fp.Footprint.RowPitch * (rows * z + r), src + rowBytes * (rowsPerSlice * z + r), copy);

    std::lock_guard lock(uploadMutex_);
    ID3D12GraphicsCommandList* cl = uploadList();
    D3D12_RESOURCE_BARRIER b = transition(t.res.Get(), t.rest, D3D12_RESOURCE_STATE_COPY_DEST, sub);
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION srcLoc{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    srcLoc.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    uploadStaging_.push_back(std::move(staging));
    uploadBytes_ += (size_t)total;
    if (uploadBytes_ > 256u * 1024 * 1024) flushUploadsLocked(); // a big load: don't pile up staging memory
}

TextureHandle D3D12Device::createTexture(const TextureDesc& d) {
    uint32_t fullChain = 1 + (uint32_t)std::floor(std::log2((double)std::max(d.width, d.height)));
    uint32_t mips = d.mipLevels == 0 ? fullChain : std::min(d.mipLevels, fullChain);
    bool is3d = d.depth > 1, depth = d.format == Format::D32_FLOAT, bc = isBlockCompressed(d.format);
    if (is3d) mips = 1;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = is3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    // D3D12 wants a block-compressed texture's top level in whole 4x4 blocks (Metal doesn't): round up. The extra
    // texels stay empty; uploads copy what fits.
    rd.Width = bc ? (d.width + 3) & ~3u : d.width;
    rd.Height = bc ? (d.height + 3) & ~3u : d.height;
    rd.DepthOrArraySize = (UINT16)(is3d ? d.depth : 1);
    rd.MipLevels = (UINT16)mips;
    rd.Format = resourceFormat(d.format);
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (depth) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    else if (!bc && !is3d && (d.renderTarget || mips > 1)) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; // mips are rendered
    if (d.storage) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE clear{};
    clear.Format = DXGI_FORMAT_D32_FLOAT;
    clear.DepthStencil.Depth = 0.0f; // reverse-Z
    TexObj t;
    HRESULT hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, kShaderRead,
                                                  depth ? &clear : nullptr, IID_PPV_ARGS(&t.res));
    if (FAILED(hr)) {
        log::error("rhi", "texture allocation failed ({}x{}, {})", d.width, d.height, hresultText(hr));
        checkRemoved(hr, "CreateCommittedResource");
        return {};
    }
    if (d.label) t.res->SetName(widen(d.label).c_str());
    t.format = d.format;
    t.width = d.width;
    t.height = d.height;
    t.depth = is3d ? d.depth : 1;
    t.mips = mips;
    t.srv = srvHeap_.alloc();
    if (t.srv == UINT32_MAX) {
        log::error("rhi", "more than {} textures", kSrvHeapSize);
        return {};
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srvFormat(d.format);
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (is3d) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = 1;
    } else {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = mips;
    }
    device_->CreateShaderResourceView(t.res.Get(), &sv, srvHeap_.cpu(t.srv));
    t.bytes = device_->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
    allocated_ += t.bytes;
    return TextureHandle{poolAlloc(textures_, freeTextures_, std::move(t))};
}

void D3D12Device::destroyTexture(TextureHandle h) {
    if (h.id < 2 || h.id >= textures_.size() || !textures_[h.id].res) return;
    TexObj& t = textures_[h.id];
    allocated_ -= t.bytes;
    retire(std::move(t.res));
    retire(t.srv);
    t = TexObj{};
    freeTextures_.push_back(h.id);
}

void D3D12Device::uploadTexture(TextureHandle h, const void* data, size_t rowBytes) {
    TexObj* t = texture(h.id);
    if (!t || !data) return;
    size_t rows = t->height, tight = (size_t)t->width * bytesPerPixel(t->format);
    if (isBlockCompressed(t->format)) {
        rows = (t->height + 3) / 4;
        tight = ((t->width + 3) / 4) * blockBytes(t->format);
    }
    if (rowBytes == 0) rowBytes = tight;
    uploadSubresource(*t, 0, t->width, t->height, t->depth, data, rowBytes, rows);
    if (t->mips > 1 && !isBlockCompressed(t->format)) {
        std::lock_guard lock(uploadMutex_);
        recordMips(uploadList(), uploadRing_, *t);
    }
}

void D3D12Device::uploadTextureLevel(TextureHandle h, uint32_t level, const void* data, size_t size) {
    TexObj* t = texture(h.id);
    if (!t || level >= t->mips || !data || !size) return;
    uint32_t w = std::max(1u, t->width >> level), hgt = std::max(1u, t->height >> level);
    size_t rowBytes, rows;
    if (isBlockCompressed(t->format)) {
        rowBytes = ((w + 3) / 4) * blockBytes(t->format);
        rows = (hgt + 3) / 4;
    } else {
        rowBytes = (size_t)w * bytesPerPixel(t->format);
        rows = hgt;
    }
    if (size < rowBytes * rows) {
        log::error("rhi", "texture level {} upload: {} bytes, needs {}", level, size, rowBytes * rows);
        return;
    }
    uploadSubresource(*t, level, w, hgt, 1, data, rowBytes, rows);
}

void D3D12Device::copyTextureLevel(TextureHandle src, uint32_t srcLevel, TextureHandle dst, uint32_t dstLevel) {
    TexObj *s = texture(src.id), *d = texture(dst.id);
    if (!s || !d || srcLevel >= s->mips || dstLevel >= d->mips) return;
    std::lock_guard lock(uploadMutex_);
    ID3D12GraphicsCommandList* cl = uploadList();
    D3D12_RESOURCE_BARRIER b[2] = {transition(s->res.Get(), s->rest, D3D12_RESOURCE_STATE_COPY_SOURCE, srcLevel),
                                   transition(d->res.Get(), d->rest, D3D12_RESOURCE_STATE_COPY_DEST, dstLevel)};
    cl->ResourceBarrier(2, b);
    D3D12_TEXTURE_COPY_LOCATION from{s->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = srcLevel;
    D3D12_TEXTURE_COPY_LOCATION to{d->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = dstLevel;
    // Levels match in size, unless block-compressed top levels were rounded up differently (createTexture): then copy
    // the whole blocks both have.
    D3D12_RESOURCE_DESC sd = s->res->GetDesc(), dd = d->res->GetDesc();
    uint32_t sw = std::max<uint32_t>(1, (uint32_t)(sd.Width >> srcLevel)), sh = std::max(1u, sd.Height >> srcLevel);
    uint32_t dw = std::max<uint32_t>(1, (uint32_t)(dd.Width >> dstLevel)), dh = std::max(1u, dd.Height >> dstLevel);
    if (sw == dw && sh == dh) {
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    } else {
        uint32_t w = std::min(sw, dw), h = std::min(sh, dh);
        if (isBlockCompressed(s->format)) w &= ~3u, h &= ~3u;
        D3D12_BOX box{0, 0, 0, w, h, 1};
        if (w && h) cl->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    cl->ResourceBarrier(2, b);
}

ID3D12PipelineState* D3D12Device::mipPipeline(DXGI_FORMAT f) {
    auto& pso = mipPsos_[(int)f];
    if (pso) return pso.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = defaultPipelineDesc();
    d.pRootSignature = mipRoot_.Get();
    d.VS = {mipVs_->GetBufferPointer(), mipVs_->GetBufferSize()};
    d.PS = {mipPs_->GetBufferPointer(), mipPs_->GetBufferSize()};
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = f;
    if (FAILED(device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))))
        log::error("rhi", "mip generation pipeline for DXGI format {} failed", (int)f);
    return pso.Get();
}

void D3D12Device::recordMips(ID3D12GraphicsCommandList* cl, GpuRing& ring, TexObj& t) {
    if (t.mips < 2 || t.depth > 1 || isBlockCompressed(t.format) || t.format == Format::D32_FLOAT) return;
    ID3D12PipelineState* pso = mipPipeline(toDxgi(t.format));
    if (!pso) return;
    cl->SetGraphicsRootSignature(mipRoot_.Get());
    cl->SetPipelineState(pso);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (uint32_t level = 1; level < t.mips; ++level) {
        uint32_t slot = ringAlloc(ring, 1);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srvFormat(t.format);
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MostDetailedMip = level - 1;
        sv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(t.res.Get(), &sv, viewCpu(slot));
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = toDxgi(t.format);
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rv.Texture2D.MipSlice = level;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvSlot();
        device_->CreateRenderTargetView(t.res.Get(), &rv, rtv);
        D3D12_RESOURCE_BARRIER b = transition(t.res.Get(), t.rest, D3D12_RESOURCE_STATE_RENDER_TARGET, level);
        cl->ResourceBarrier(1, &b);
        uint32_t w = std::max(1u, t.width >> level), h = std::max(1u, t.height >> level);
        D3D12_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
        D3D12_RECT sc{0, 0, (LONG)w, (LONG)h};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->SetGraphicsRootDescriptorTable(0, viewGpu(slot));
        cl->DrawInstanced(3, 1, 0, 0);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(1, &b);
    }
}

BufferHandle D3D12Device::createBuffer(const BufferDesc& d) {
    BufObj b;
    b.size = std::max<size_t>(d.size, 4);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, (b.size + 255) & ~UINT64(255), 1, 1, 1,
                           DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&b.res)); // zero-filled
    if (FAILED(hr)) {
        log::error("rhi", "buffer allocation failed ({} bytes, {})", d.size, hresultText(hr));
        checkRemoved(hr, "CreateCommittedResource");
        return {};
    }
    if (d.label) b.res->SetName(widen(d.label).c_str());
    if (d.data && d.size) {
        uint8_t* cpu = nullptr;
        ComPtr<ID3D12Resource> staging = stagingBuffer(d.size, cpu);
        if (!staging || !cpu) {
            log::error("rhi", "buffer upload: staging allocation of {} bytes failed", d.size);
            return {};
        }
        memcpy(cpu, d.data, d.size);
        std::lock_guard lock(uploadMutex_);
        // Buffers in COMMON promote to COPY_DEST here and decay back when the upload list finishes.
        uploadList()->CopyBufferRegion(b.res.Get(), 0, staging.Get(), 0, d.size);
        uploadStaging_.push_back(std::move(staging));
        uploadBytes_ += d.size;
    }
    allocated_ += rd.Width;
    return BufferHandle{poolAlloc(buffers_, freeBuffers_, std::move(b))};
}

void D3D12Device::destroyBuffer(BufferHandle h) {
    if (h.id == 0 || h.id >= buffers_.size() || !buffers_[h.id].res) return;
    allocated_ -= (buffers_[h.id].size + 255) & ~UINT64(255);
    retire(std::move(buffers_[h.id].res));
    buffers_[h.id] = BufObj{};
    freeBuffers_.push_back(h.id);
}

SamplerHandle D3D12Device::createSampler(const SamplerDesc& d) {
    D3D12_SAMPLER_DESC s{};
    bool linear = d.filter == Filter::Linear;
    uint32_t aniso = std::clamp<uint32_t>(d.maxAnisotropy, 1, 16);
    if (d.compare != CompareOp::Always) {
        s.Filter = linear ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        s.ComparisonFunc = toD3d(d.compare);
        aniso = 1;
    } else {
        s.Filter = !linear ? D3D12_FILTER_MIN_MAG_MIP_POINT
                   : aniso > 1 ? D3D12_FILTER_ANISOTROPIC
                               : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    }
    s.AddressU = s.AddressV = s.AddressW = toD3d(d.address);
    if (d.clampV) s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxAnisotropy = aniso;
    s.MinLOD = 0;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    samplers_.push_back(s);
    return SamplerHandle{(uint32_t)samplers_.size() - 1};
}

// --- pipelines ---

bool D3D12Device::compile(const std::string& source, const std::string& entry, const wchar_t* profile,
                          ComPtr<IDxcBlob>& out, std::string& error) {
    std::wstring e = widen(entry);
    // HLSL 2018: Slang writes per-component ternaries on vectors, which 2021 rejects.
    const wchar_t* args[] = {L"-E", e.c_str(), L"-T", profile, L"-HV", L"2018", L"-O3", L"-Qstrip_reflect",
                             L"-Wno-ignored-attributes"};
    DxcBuffer buf{source.data(), source.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    if (FAILED(dxc_->Compile(&buf, args, (UINT32)std::size(args), nullptr, IID_PPV_ARGS(&result)))) {
        error = "DXC could not run";
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    ComPtr<IDxcBlobUtf8> errors;
    result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
    if (FAILED(status)) {
        error = "DXC (" + entry + "): " + (errors && errors->GetStringLength() ? errors->GetStringPointer() : "failed");
        return false;
    }
    if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&out), nullptr)) || !out) {
        error = "DXC (" + entry + ") produced no DXIL";
        return false;
    }
    return true;
}

// The block of one entry point in the shader compiler's HLSL, or empty.
std::string entryBlock(const std::string& source, const std::string& entry) {
    std::string marker = "//!entry " + entry + " ";
    size_t at = source.find(marker);
    if (at == std::string::npos) return {};
    size_t end = source.find("//!entry ", at + marker.size());
    return source.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

// Every register a block declares ("<type> <name> : register(t3, space1)").
void parseRegisters(const std::string& block, std::vector<Decl>& out) {
    static const std::regex reg(R"(register\(([tbs])(\d+)(?:,\s*space(\d+))?\))");
    size_t lineStart = 0;
    while (lineStart < block.size()) {
        size_t lineEnd = block.find('\n', lineStart);
        if (lineEnd == std::string::npos) lineEnd = block.size();
        std::string line = block.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        std::smatch m;
        if (line.find("register(") == std::string::npos || !std::regex_search(line, m, reg)) continue;
        Decl d;
        d.cls = m[1].str()[0];
        d.reg = (uint32_t)std::stoul(m[2].str());
        d.space = m[3].matched ? (uint32_t)std::stoul(m[3].str()) : 0;
        size_t t = line.find_first_not_of(" \t");
        if (line.compare(t, 9, "Texture3D") == 0) d.dim = 3;
        else if (line.compare(t, 11, "TextureCube") == 0) d.dim = 4;
        bool known = false;
        for (auto& o : out) known |= o.cls == d.cls && o.reg == d.reg && o.space == d.space;
        if (!known) out.push_back(d);
    }
}

// D3D leaves the base vertex out of SV_VertexID; the RHI promises it in. Take it from a root constant instead.
bool patchVertexId(std::string& block, const std::string& entry) {
    std::regex sig("\\b" + entry + R"(\s*\(([^)]*)\))");
    std::smatch m;
    if (!std::regex_search(block, m, sig)) return false;
    std::string params = m[1].str();
    std::smatch p;
    static const std::regex vid(R"((\w+)\s+(\w+)\s*:\s*SV_VertexID)");
    if (!std::regex_search(params, p, vid)) return true; // the entry doesn't read the vertex id
    std::string type = p[1].str(), name = p[2].str();
    params = p.prefix().str() + "uint kairnRawVertexId : SV_VertexID" + p.suffix().str();
    size_t sigStart = (size_t)m.position(0), sigEnd = sigStart + (size_t)m.length(0);
    size_t brace = block.find('{', sigEnd);
    if (brace == std::string::npos) return false;
    std::string body = "\n    " + type + " " + name + " = (" + type + ")(kairnRawVertexId + (uint)kairnBaseVertex);";
    block = block.substr(0, sigStart) + entry + "(" + params + ")" + block.substr(sigEnd, brace + 1 - sigEnd) + body +
            block.substr(brace + 1);
    block = "cbuffer KairnDraw : register(b0, space9) { int kairnBaseVertex; };\n" + block;
    return true;
}

ID3D12RootSignature* D3D12Device::rootSignature(const std::vector<Decl>& decls, PipelineObj& p, std::string& error) {
    std::vector<Decl> bufs, texs, samps;
    for (auto& d : decls) {
        if (d.cls == 'b' || (d.cls == 't' && d.space == 1)) bufs.push_back(d);
        else if (d.cls == 't') texs.push_back(d);
        else if (d.cls == 's') samps.push_back(d);
    }
    auto byReg = [](const Decl& a, const Decl& b) { return a.reg < b.reg; };
    std::sort(bufs.begin(), bufs.end(), byReg);
    std::sort(texs.begin(), texs.end(), byReg);
    std::sort(samps.begin(), samps.end(), byReg);
    std::string key;
    std::vector<D3D12_ROOT_PARAMETER1> params;
    D3D12_ROOT_PARAMETER1 c{};
    c.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    c.Constants = {0, 9, 1};
    c.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params.push_back(c);
    for (auto& b : bufs) {
        if (b.reg >= kMaxBufferSlots) {
            error = "buffer slot " + std::to_string(b.reg) + " is above the backend's " + std::to_string(kMaxBufferSlots);
            return nullptr;
        }
        D3D12_ROOT_PARAMETER1 r{};
        r.ParameterType = b.cls == 'b' ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_SRV;
        r.Descriptor = {b.reg, b.cls == 'b' ? 0u : 1u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        r.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p.buffers.push_back({b.reg, (uint32_t)params.size(), b.cls == 'b'});
        params.push_back(r);
        key += (b.cls == 'b' ? "b" : "t") + std::to_string(b.reg) + ",";
    }
    std::vector<D3D12_DESCRIPTOR_RANGE1> texRanges, sampRanges;
    for (auto& t : texs) {
        if (t.reg >= kMaxTextureSlots) {
            error = "texture slot " + std::to_string(t.reg) + " is above the backend's " + std::to_string(kMaxTextureSlots);
            return nullptr;
        }
        texRanges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, t.reg, 0,
                             D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
                             (UINT)texRanges.size()});
        p.textures.push_back({t.reg, t.dim});
        key += "T" + std::to_string(t.reg) + ",";
    }
    for (auto& s : samps) {
        if (s.reg >= kMaxSamplerSlots) {
            error = "sampler slot " + std::to_string(s.reg) + " is above the backend's " + std::to_string(kMaxSamplerSlots);
            return nullptr;
        }
        sampRanges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, s.reg, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE,
                              (UINT)sampRanges.size()});
        p.samplers.push_back(s.reg);
        key += "S" + std::to_string(s.reg) + ",";
    }
    if (!texRanges.empty()) {
        D3D12_ROOT_PARAMETER1 t{};
        t.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        t.DescriptorTable = {(UINT)texRanges.size(), texRanges.data()};
        t.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p.textureParam = (int)params.size();
        params.push_back(t);
    }
    if (!sampRanges.empty()) {
        D3D12_ROOT_PARAMETER1 s{};
        s.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        s.DescriptorTable = {(UINT)sampRanges.size(), sampRanges.data()};
        s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p.samplerParam = (int)params.size();
        params.push_back(s);
    }
    if (1 + 2 * bufs.size() + (texRanges.empty() ? 0 : 1) + (sampRanges.empty() ? 0 : 1) > 64) {
        error = std::to_string(bufs.size()) + " buffers exceed a root signature's 64 DWORDs";
        return nullptr;
    }
    auto& root = roots_[key];
    if (root) return root.Get();
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1 = {(UINT)params.size(), params.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&rs, &blob, &err);
    if (FAILED(hr) || FAILED(hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                 IID_PPV_ARGS(&root)))) {
        error = "root signature: " + (err ? std::string((const char*)err->GetBufferPointer(), err->GetBufferSize())
                                          : hresultText(hr));
        roots_.erase(key);
        return nullptr;
    }
    return root.Get();
}

PipelineHandle D3D12Device::createPipeline(const GraphicsPipelineDesc& d, std::string& error) {
    auto p = std::make_unique<PipelineObj>();
    p->label = d.label;
    std::string vsBlock = entryBlock(d.source, d.vertexEntry);
    std::string psBlock = d.fragmentEntry.empty() ? std::string() : entryBlock(d.source, d.fragmentEntry);
    if (vsBlock.empty() || (psBlock.empty() && !d.fragmentEntry.empty())) {
        error = "entry point not found: " + (vsBlock.empty() ? d.vertexEntry : d.fragmentEntry) +
                " (hint: the source must be HLSL from the shader compiler, with //!entry markers)";
        return {};
    }
    std::vector<Decl> decls;
    parseRegisters(vsBlock, decls);
    parseRegisters(psBlock, decls);
    if (!patchVertexId(vsBlock, d.vertexEntry)) {
        error = "could not find the signature of " + d.vertexEntry + " in the HLSL";
        return {};
    }
    bool rq = vsBlock.find("RayQuery") != std::string::npos || psBlock.find("RayQuery") != std::string::npos;
    if (!compile(vsBlock, d.vertexEntry, rq ? L"vs_6_5" : L"vs_6_0", p->vs, error)) return {};
    if (!psBlock.empty() && !compile(psBlock, d.fragmentEntry, rq ? L"ps_6_5" : L"ps_6_0", p->ps, error)) return {};
    ID3D12RootSignature* root = rootSignature(decls, *p, error);
    if (!root) return {};
    p->root = root;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC& g = p->desc;
    g = defaultPipelineDesc();
    g.pRootSignature = root;
    g.VS = {p->vs->GetBufferPointer(), p->vs->GetBufferSize()};
    if (p->ps) g.PS = {p->ps->GetBufferPointer(), p->ps->GetBufferSize()};
    g.BlendState.IndependentBlendEnable = TRUE; // blending applies to target 0 only
    if (d.blend != GraphicsPipelineDesc::Blend::None) {
        auto& rt = g.BlendState.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        switch (d.blend) {
        case GraphicsPipelineDesc::Blend::Premultiplied:
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            break;
        case GraphicsPipelineDesc::Blend::Constant:
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
            break;
        case GraphicsPipelineDesc::Blend::Additive:
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ONE;
            break;
        default: // Alpha
            rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            break;
        }
    }
    g.RasterizerState.FrontCounterClockwise = TRUE;
    if (d.depthFormat != Format::Unknown) {
        g.DepthStencilState.DepthEnable = TRUE;
        g.DepthStencilState.DepthWriteMask = d.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        g.DepthStencilState.DepthFunc = toD3d(d.depthCompare);
        g.DSVFormat = toDxgi(d.depthFormat);
    }
    Format colors[4] = {d.colorFormat, d.colorFormat1, d.colorFormat2, d.colorFormat3};
    for (Format f : colors) {
        if (f == Format::Unknown) break;
        g.RTVFormats[g.NumRenderTargets++] = toDxgi(f);
    }
    // Make the default variant now so a bad pipeline fails here, with its name, not mid-frame.
    float noBias[3] = {0, 0, 0};
    if (!variant(*p, CullMode::None, false, noBias)) {
        error = "CreateGraphicsPipelineState failed for '" + d.label + "' (hint: KAIRN_D3D12_DEBUG=1 says why)";
        return {};
    }
    return PipelineHandle{poolAlloc(pipelines_, freePipelines_, std::move(p))};
}

ID3D12PipelineState* D3D12Device::variant(const PipelineObj& cp, CullMode cull, bool wire, const float bias[3]) {
    auto& p = const_cast<PipelineObj&>(cp);
    auto key = std::make_tuple((int)cull, wire, bias[0], bias[1], bias[2]);
    auto it = p.variants.find(key);
    if (it != p.variants.end()) return it->second.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g = p.desc;
    g.RasterizerState.CullMode = cull == CullMode::Back    ? D3D12_CULL_MODE_BACK
                                 : cull == CullMode::Front ? D3D12_CULL_MODE_FRONT
                                                           : D3D12_CULL_MODE_NONE;
    g.RasterizerState.FillMode = wire ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    g.RasterizerState.DepthBias = (INT)std::lround(bias[0]);
    g.RasterizerState.SlopeScaledDepthBias = bias[1];
    g.RasterizerState.DepthBiasClamp = bias[2];
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = device_->CreateGraphicsPipelineState(&g, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        log::error("rhi", "pipeline '{}' variant failed ({})", p.label, hresultText(hr));
        checkRemoved(hr, "CreateGraphicsPipelineState");
        return nullptr;
    }
    if (!p.label.empty()) pso->SetName(widen(p.label).c_str());
    return (p.variants[key] = pso).Get();
}

// --- frames and submission ---

uint64_t D3D12Device::submit(D3D12CommandList& cmd, bool closing) {
    HRESULT hr = cmd.list()->Close();
    if (FAILED(hr)) log::error("rhi", "command list Close failed ({}) (hint: KAIRN_D3D12_DEBUG=1)", hresultText(hr));
    flushUploads();
    ID3D12CommandList* lists[] = {cmd.list()};
    queue_->ExecuteCommandLists(1, lists);
    uint64_t v = signal();
    for (Arena* a : cmd.takeArenas()) retired_.push_back({v, Retired{a}});
    if (closing && --openLists_ == 0) {
        for (auto& r : untagged_) retired_.push_back({v, std::move(r)});
        untagged_.clear();
    }
    return v;
}

CommandList* D3D12Device::beginFrame() {
    if (width_ == 0 || height_ == 0 || frameOpen_) return nullptr;
    uint32_t slot = (uint32_t)(frameCount_ % kFramesInFlight);
    wait(frameFence_[slot]);
    reclaim();
    if (frameTimed_[slot] && tickMs_ > 0) {
        D3D12_RANGE r{slot * 16, slot * 16 + 16};
        uint64_t* t = nullptr;
        if (SUCCEEDED(queryReadback_->Map(0, &r, (void**)&t))) {
            gpuMs_ = (float)((double)(t[slot * 2 + 1] - t[slot * 2]) * tickMs_);
            D3D12_RANGE none{0, 0};
            queryReadback_->Unmap(0, &none);
        }
    }
    frameAlloc_[slot]->Reset();
    frameCmd_.begin(frameAlloc_[slot].Get(), false, 0);
    textures_[1].res = backbuffers_[swap_->GetCurrentBackBufferIndex()];
    if (queryHeap_) frameCmd_.list()->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    ++openLists_;
    frameOpen_ = true;
    return &frameCmd_;
}

void D3D12Device::endFrame() {
    if (!frameOpen_) return;
    uint32_t slot = (uint32_t)(frameCount_ % kFramesInFlight);
    ID3D12GraphicsCommandList* cl = frameCmd_.list();
    if (queryHeap_) {
        cl->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cl->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, queryReadback_.Get(), slot * 16);
        frameTimed_[slot] = true;
    }
    uint64_t v = submit(frameCmd_, true);
    frameRing_.marks.push_back({v, frameRing_.head});
    auto t0 = std::chrono::steady_clock::now();
    HRESULT hr = swap_->Present(1, 0);
    checkRemoved(hr, "Present");
    float presentMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (presentMs > 1000) log::warn("rhi", "Present took {:.0f} ms (frame {})", presentMs, frameCount_);
    frameFence_[slot] = signal(); // after Present, so reusing this slot's allocator also waits for the flip
    textures_[1].res.Reset();
    frameOpen_ = false;
    ++frameCount_;
}

void D3D12Device::resize(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || (w == width_ && h == height_) || frameOpen_) return;
    waitIdle();
    for (auto& b : backbuffers_) b.Reset();
    textures_[1].res.Reset();
    HRESULT hr = swap_->ResizeBuffers(kFramesInFlight, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
        log::error("rhi", "swap chain resize to {}x{} failed ({})", w, h, hresultText(hr));
        checkRemoved(hr, "ResizeBuffers");
        return;
    }
    width_ = w;
    height_ = h;
    createBackbuffers();
}

CommandList* D3D12Device::beginImmediate(bool profile) {
    reclaim();
    immAlloc_->Reset();
    immCmd_.begin(immAlloc_.Get(), profile, kImmQueryBase);
    if (queryHeap_) immCmd_.list()->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, immCmd_.queryNext_++);
    ++openLists_;
    return &immCmd_;
}

void D3D12Device::submitImmediateAndWait() {
    ID3D12GraphicsCommandList* cl = immCmd_.list();
    uint32_t count = 0;
    if (queryHeap_) {
        cl->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, immCmd_.queryNext_++);
        count = immCmd_.queryNext_ - kImmQueryBase;
        cl->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, kImmQueryBase, count, queryReadback_.Get(),
                             kImmQueryBase * 8);
    }
    uint64_t v = submit(immCmd_, true);
    immRing_.marks.push_back({v, immRing_.head});
    wait(v);
    reclaim();
    if (count >= 2 && tickMs_ > 0) {
        D3D12_RANGE r{kImmQueryBase * 8, (kImmQueryBase + count) * 8};
        uint64_t* t = nullptr;
        if (SUCCEEDED(queryReadback_->Map(0, &r, (void**)&t))) {
            uint64_t* q = t + kImmQueryBase;
            immGpuMs_ = (float)((double)(q[count - 1] - q[0]) * tickMs_);
            if (immCmd_.profiling_ && !immCmd_.marks_.empty()) {
                immProfile_.clear();
                for (size_t i = 0; i < immCmd_.marks_.size(); ++i)
                    immProfile_.push_back({immCmd_.marks_[i], (float)((double)(q[i + 1] - q[i]) * tickMs_)});
                immProfile_.push_back({"other", (float)((double)(q[count - 1] - q[count - 2]) * tickMs_)});
            }
            D3D12_RANGE none{0, 0};
            queryReadback_->Unmap(0, &none);
        }
    }
}

bool D3D12Device::readTexture(TextureHandle h, std::vector<uint8_t>& out, uint32_t& w, uint32_t& hgt) {
    TexObj* t = texture(h.id);
    if (!t || bytesPerPixel(t->format) != 4 || isBlockCompressed(t->format)) return false;
    D3D12_RESOURCE_DESC rd = t->res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    device_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &rowSize, &total);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, IID_PPV_ARGS(&rb))))
        return false;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl))))
        return false;
    D3D12_RESOURCE_BARRIER b = transition(t->res.Get(), t->rest, D3D12_RESOURCE_STATE_COPY_SOURCE, 0);
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{t->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
    cl->Close();
    flushUploads();
    ID3D12CommandList* lists[] = {cl.Get()};
    queue_->ExecuteCommandLists(1, lists);
    wait(signal());
    w = t->width;
    hgt = t->height;
    out.resize((size_t)w * hgt * 4);
    uint8_t* p = nullptr;
    D3D12_RANGE r{0, (SIZE_T)total};
    if (FAILED(rb->Map(0, &r, (void**)&p))) return false;
    for (uint32_t y = 0; y < hgt; ++y) memcpy(out.data() + (size_t)y * w * 4, p + (size_t)y * fp.Footprint.RowPitch, (size_t)w * 4);
    D3D12_RANGE none{0, 0};
    rb->Unmap(0, &none);
    return true;
}

// --- command list ---

bool D3D12CommandList::create(ID3D12Device* d, ID3D12CommandAllocator* alloc) {
    if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl_)))) return false;
    cl_->Close();
    return true;
}

void D3D12CommandList::begin(ID3D12CommandAllocator* alloc, bool profile, uint32_t queryBase) {
    cl_->Reset(alloc, nullptr);
    dev_->setHeaps(cl_.Get());
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    arenas_.clear();
    pipe_ = nullptr;
    forgetBoundState();
    std::fill(std::begin(bufs_), std::end(bufs_), 0);
    std::fill(std::begin(tex_), std::end(tex_), 0);
    std::fill(std::begin(vtex_), std::end(vtex_), 0);
    std::fill(std::begin(samp_), std::end(samp_), 0);
    cull_ = CullMode::None;
    wire_ = false;
    bias_[0] = bias_[1] = bias_[2] = 0;
    lastTable_.clear();
    boundIndices_ = 0;
    profiling_ = profile;
    marks_.clear();
    queryBase_ = queryNext_ = queryBase;
}

void D3D12CommandList::beginRenderPass(const RenderPassDesc& desc) {
    passTargets_.clear();
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
    UINT nRtv = 0;
    TextureHandle colors[4] = {desc.color, desc.color1, desc.color2, desc.color3};
    TexObj* first = nullptr;
    for (int k = 0; k < 4; ++k) {
        TexObj* t = dev_->texture(colors[k].id);
        if (!t) {
            if (k == 0 && colors[0]) log::error("rhi", "render pass color target {} does not exist", colors[0].id);
            if (k == 0) continue;
            break;
        }
        if (!first) first = t;
        barriers.push_back(transition(t->res.Get(), t->rest, D3D12_RESOURCE_STATE_RENDER_TARGET));
        passTargets_.push_back({colors[k].id, D3D12_RESOURCE_STATE_RENDER_TARGET});
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = toDxgi(t->format);
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rtvs[nRtv] = dev_->rtvSlot();
        dev_->dev()->CreateRenderTargetView(t->res.Get(), &rv, rtvs[nRtv]);
        ++nRtv;
    }
    TexObj* depth = dev_->texture(desc.depth.id);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    if (depth) {
        if (!first) first = depth;
        barriers.push_back(transition(depth->res.Get(), depth->rest, D3D12_RESOURCE_STATE_DEPTH_WRITE));
        passTargets_.push_back({desc.depth.id, D3D12_RESOURCE_STATE_DEPTH_WRITE});
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsv = dev_->dsvSlot();
        dev_->dev()->CreateDepthStencilView(depth->res.Get(), &dv, dsv);
    }
    if (!barriers.empty()) cl_->ResourceBarrier((UINT)barriers.size(), barriers.data());
    cl_->OMSetRenderTargets(nRtv, nRtv ? rtvs : nullptr, FALSE, depth ? &dsv : nullptr);
    for (UINT k = 0; k < nRtv; ++k) {
        bool firstColor = k == 0 && desc.color;
        if (firstColor ? desc.clear : !desc.loadExtra) {
            static const float zero[4] = {0, 0, 0, 0};
            cl_->ClearRenderTargetView(rtvs[k], firstColor ? desc.clearColor : zero, 0, nullptr);
        }
    }
    if (depth && desc.clear) cl_->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, desc.clearDepth, 0, 0, nullptr);
    passW_ = first ? first->width : 0;
    passH_ = first ? first->height : 0;
    setViewport(0, 0, (float)passW_, (float)passH_);
    setScissor(0, 0, 0, 0);
}

void D3D12CommandList::endRenderPass() {
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    for (auto& [id, state] : passTargets_)
        if (TexObj* t = dev_->texture(id)) barriers.push_back(transition(t->res.Get(), state, t->rest));
    if (!barriers.empty()) cl_->ResourceBarrier((UINT)barriers.size(), barriers.data());
    passTargets_.clear();
}

void D3D12CommandList::mark(const char* label) {
    if (!profiling_ || !dev_->queries() || !passTargets_.empty() || queryNext_ + 2 >= kQueryCount) return;
    cl_->EndQuery(dev_->queries(), D3D12_QUERY_TYPE_TIMESTAMP, queryNext_++);
    marks_.push_back(label);
}

void D3D12CommandList::setPipeline(PipelineHandle p) {
    const PipelineObj* obj = dev_->pipeline(p.id);
    if (obj) pipe_ = obj;
}

bool D3D12CommandList::transient(const void* data, size_t size, D3D12_GPU_VIRTUAL_ADDRESS& va) {
    if (size > kArenaSize) {
        log::error("rhi", "{} bytes of transient data exceed the {} byte arena; split the upload", size, kArenaSize);
        return false;
    }
    Arena* a = arenas_.empty() ? nullptr : arenas_.back();
    size_t aligned = a ? (a->offset + 255) & ~size_t(255) : 0;
    if (!a || aligned + size > kArenaSize) {
        a = dev_->acquireArena();
        if (!a) return false;
        arenas_.push_back(a);
        aligned = 0;
    }
    memcpy(a->cpu + aligned, data, size);
    a->offset = aligned + size;
    va = a->gpu + aligned;
    return true;
}

void D3D12CommandList::setData(uint32_t slot, const void* data, size_t size) {
    D3D12_GPU_VIRTUAL_ADDRESS va;
    if (slot >= kMaxBufferSlots || !transient(data, size, va)) return;
    bufs_[slot] = va;
    bufDirty_ = true;
}

void D3D12CommandList::setBuffer(uint32_t slot, BufferHandle b, size_t offset) {
    if (slot >= kMaxBufferSlots) return;
    BufObj* buf = dev_->buffer(b.id);
    bufs_[slot] = buf ? buf->res->GetGPUVirtualAddress() + offset : 0;
    bufDirty_ = true;
}

bool D3D12CommandList::flush(int32_t baseVertex) {
    if (!pipe_) return false;
    ID3D12PipelineState* pso = dev_->variant(*pipe_, cull_, wire_, bias_);
    if (!pso) return false;
    if (pso != boundPso_) {
        cl_->SetPipelineState(pso);
        boundPso_ = pso;
    }
    if (pipe_->root.Get() != boundRoot_) {
        cl_->SetGraphicsRootSignature(pipe_->root.Get());
        boundRoot_ = pipe_->root.Get();
        bufDirty_ = texDirty_ = sampDirty_ = true;
        lastTable_.clear();
    }
    cl_->SetGraphicsRoot32BitConstant(0, (UINT)baseVertex, 0);
    if (bufDirty_) {
        for (auto& b : pipe_->buffers) {
            D3D12_GPU_VIRTUAL_ADDRESS va = bufs_[b.slot] ? bufs_[b.slot] : dev_->zeroBuffer();
            if (b.cbv) cl_->SetGraphicsRootConstantBufferView(b.param, va);
            else cl_->SetGraphicsRootShaderResourceView(b.param, va);
        }
        bufDirty_ = false;
    }
    if (texDirty_ && pipe_->textureParam >= 0) {
        // Which CPU SRV each table entry copies (vertex-stage bindings fill slots the fragment stage left empty).
        std::vector<uint32_t> table;
        table.reserve(pipe_->textures.size());
        for (auto& [slot, dim] : pipe_->textures) {
            uint32_t id = tex_[slot] ? tex_[slot] : vtex_[slot];
            TexObj* t = dev_->texture(id);
            table.push_back(t ? t->srv : UINT32_MAX - (uint32_t)dim);
        }
        if (table != lastTable_) {
            uint32_t start = dev_->ringAlloc(*ring_, (uint32_t)table.size());
            for (size_t i = 0; i < table.size(); ++i) {
                uint32_t s = table[i];
                D3D12_CPU_DESCRIPTOR_HANDLE src = s >= UINT32_MAX - 4 ? dev_->nullSrv((int)(UINT32_MAX - s)) : dev_->srvCpu(s);
                dev_->dev()->CopyDescriptorsSimple(1, dev_->viewCpu(start + (uint32_t)i), src,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            lastTable_ = std::move(table);
            lastTableGpu_ = dev_->viewGpu(start);
        }
        cl_->SetGraphicsRootDescriptorTable(pipe_->textureParam, lastTableGpu_);
        texDirty_ = false;
    }
    if (sampDirty_ && pipe_->samplerParam >= 0) {
        std::vector<uint32_t> ids;
        for (uint32_t s : pipe_->samplers) ids.push_back(samp_[s]);
        cl_->SetGraphicsRootDescriptorTable(pipe_->samplerParam, dev_->samplerTable(ids));
        sampDirty_ = false;
    }
    return true;
}

void D3D12CommandList::drawIndexed(BufferHandle indices, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex,
                                   uint32_t instanceCount) {
    BufObj* b = dev_->buffer(indices.id);
    if (!b || !flush(baseVertex)) return;
    if (boundIndices_ != indices.id) {
        D3D12_INDEX_BUFFER_VIEW v{b->res->GetGPUVirtualAddress(), (UINT)b->size, DXGI_FORMAT_R32_UINT};
        cl_->IASetIndexBuffer(&v);
        boundIndices_ = indices.id;
    }
    cl_->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, 0, 0);
}

void D3D12CommandList::generateMips(TextureHandle t) {
    TexObj* tex = dev_->texture(t.id);
    if (!tex || tex->mips < 2) return;
    dev_->recordMips(cl_.Get(), *ring_, *tex);
    forgetBoundState();
    lastTable_.clear();
}

} // namespace

std::unique_ptr<Device> createD3D12Device(SDL_Window* window, std::string& error) {
    auto dev = std::make_unique<D3D12Device>();
    if (!dev->init(window, error)) return nullptr;
    return dev;
}

} // namespace kairn::rhi
