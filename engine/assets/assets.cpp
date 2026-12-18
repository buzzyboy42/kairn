#include "assets/assets.h"

#include "assets/textures.h"
#include "core/cook.h"
#include "core/jobs.h"
#include "core/log.h"

#include <meshoptimizer.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_GIF
#define STBI_NO_PIC
#define STBI_NO_PNM
#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <format>

namespace fs = std::filesystem;

namespace kairn {
struct ProcessedPart {
    std::vector<Vertex> vertices;
    std::vector<SkinVertex> skin;  // parallel to vertices (empty = rigid)
    std::vector<uint32_t> indices; // all LODs concatenated
    std::vector<LodRange> lods;    // firstIndex relative to this part
    float3 center;
    float radius = 0;
    float uvMeters = 0;
};

struct PreparedModel {
    bool cpuCopies = true; // keep collision and HLOD geometry (not needed for HLOD proxies themselves)
    ModelData data;
    std::vector<ProcessedPart> parts;
    std::vector<ReadyImage> images;
};

namespace {

std::atomic<bool> g_bcTextures{false}; // the GPU samples BC formats: textures are prepared compressed

// ---------- the cooked model file (docs/shipping.md) ----------
// Bump when the file layout or what prepare() produces changes: old cooked files are then rebuilt.
constexpr uint32_t kCookMagic = 0x4c444d53; // "SMDL"
constexpr uint32_t kCookVersion = 3; // 2: uvMeters per part, 3: area-weighted uvMeters

void writeSkin(cook::Writer& w, const SkinData& s) {
    w.pod<uint64_t>(s.joints.size());
    for (const Joint& j : s.joints) {
        w.str(j.name);
        w.pod(j.parent);
        w.pod(j.base);
        w.pod(j.inverseBind);
        w.pod(j.t);
        w.pod(j.r);
        w.pod(j.s);
    }
    w.pod<uint64_t>(s.clips.size());
    for (const AnimClip& c : s.clips) {
        w.str(c.name);
        w.pod(c.duration);
        w.pod<uint64_t>(c.channels.size());
        for (const AnimChannel& ch : c.channels) {
            w.pod(ch.joint);
            w.pod(ch.path);
            w.pod(ch.step);
            w.vec(ch.times);
            w.vec(ch.values);
        }
    }
    w.pod<uint64_t>(s.bonePoints.size());
    for (auto& v : s.bonePoints) w.vec(v);
}

std::shared_ptr<SkinData> readSkin(cook::Reader& r) {
    auto s = std::make_shared<SkinData>();
    uint64_t n = r.pod<uint64_t>();
    for (uint64_t i = 0; i < n && r.ok; ++i) {
        Joint j;
        j.name = r.str();
        j.parent = r.pod<int32_t>();
        j.base = r.pod<float4x4>();
        j.inverseBind = r.pod<float4x4>();
        j.t = r.pod<float3>();
        j.r = r.pod<quat>();
        j.s = r.pod<float3>();
        s->joints.push_back(std::move(j));
    }
    n = r.pod<uint64_t>();
    for (uint64_t i = 0; i < n && r.ok; ++i) {
        AnimClip c;
        c.name = r.str();
        c.duration = r.pod<float>();
        uint64_t m = r.pod<uint64_t>();
        for (uint64_t k = 0; k < m && r.ok; ++k) {
            AnimChannel ch;
            ch.joint = r.pod<uint32_t>();
            ch.path = r.pod<AnimChannel::Path>();
            ch.step = r.pod<bool>();
            r.vec(ch.times);
            r.vec(ch.values);
            c.channels.push_back(std::move(ch));
        }
        s->clips.push_back(std::move(c));
    }
    n = r.pod<uint64_t>();
    for (uint64_t i = 0; i < n && r.ok; ++i) {
        s->bonePoints.emplace_back();
        r.vec(s->bonePoints.back());
    }
    return s;
}

} // namespace

// The prepared model as a file: what it was cooked from (to see when that changes), then everything finish() needs.
static bool writeCooked(const fs::path& file, const std::vector<cook::Stamp>& deps, const PreparedModel& pm) {
    cook::Writer w;
    w.pod(kCookMagic);
    w.pod(kCookVersion);
    w.pod<uint8_t>(g_bcTextures ? 1 : 0);
    w.pod<uint64_t>(deps.size());
    for (auto& d : deps) {
        w.str(d.path);
        w.pod(d.size);
        w.pod(d.mtime);
    }
    const ModelData& data = pm.data;
    w.vec(data.nodes);
    w.vec(data.materials);
    w.pod<uint64_t>(pm.parts.size());
    for (size_t i = 0; i < pm.parts.size(); ++i) {
        const ProcessedPart& p = pm.parts[i];
        w.pod(data.parts[i].material);
        w.vec(p.vertices);
        w.vec(p.skin);
        w.vec(p.indices);
        w.vec(p.lods);
        w.pod(p.center);
        w.pod(p.radius);
        w.pod(p.uvMeters);
    }
    w.pod<uint64_t>(pm.images.size());
    for (const ReadyImage& im : pm.images) {
        w.str(im.error);
        w.pod(im.w);
        w.pod(im.h);
        w.pod(im.format);
        w.pod(im.mean);
        w.pod<uint64_t>(im.levels.size());
        for (auto& l : im.levels) w.vec(l);
    }
    w.pod<uint8_t>(data.skin ? 1 : 0);
    if (data.skin) writeSkin(w, *data.skin);
    return cook::writeFile(file, w.buf.data(), w.buf.size());
}

// false when there is no cooked file, it is from another version, or a source changed since.
static bool readCooked(const fs::path& file, PreparedModel& pm) {
    std::vector<uint8_t> bytes;
    if (!cook::readFile(file, bytes)) return false;
    cook::Reader r(bytes);
    if (r.pod<uint32_t>() != kCookMagic || r.pod<uint32_t>() != kCookVersion) return false;
    if (r.pod<uint8_t>() != (g_bcTextures ? 1 : 0)) return false;
    uint64_t ndeps = r.pod<uint64_t>();
    for (uint64_t i = 0; i < ndeps && r.ok; ++i) {
        cook::Stamp s;
        s.path = r.str();
        s.size = r.pod<uint64_t>();
        s.mtime = r.pod<int64_t>();
        if (r.ok && !cook::unchanged(s)) return false;
    }
    ModelData& data = pm.data;
    r.vec(data.nodes);
    r.vec(data.materials);
    uint64_t nparts = r.pod<uint64_t>();
    for (uint64_t i = 0; i < nparts && r.ok; ++i) {
        PartData pd;
        pd.material = r.pod<uint32_t>();
        data.parts.push_back(std::move(pd));
        ProcessedPart p;
        r.vec(p.vertices);
        r.vec(p.skin);
        r.vec(p.indices);
        r.vec(p.lods);
        p.center = r.pod<float3>();
        p.radius = r.pod<float>();
        p.uvMeters = r.pod<float>();
        pm.parts.push_back(std::move(p));
    }
    uint64_t nimages = r.pod<uint64_t>();
    for (uint64_t i = 0; i < nimages && r.ok; ++i) {
        ReadyImage im;
        im.error = r.str();
        im.w = r.pod<uint32_t>();
        im.h = r.pod<uint32_t>();
        im.format = r.pod<rhi::Format>();
        im.mean = r.pod<float3>();
        // Levels larger than kStreamFloor are not read now: texture streaming loads them by offset when needed.
        uint64_t nl = r.pod<uint64_t>();
        im.file = file;
        for (uint64_t k = 0; k < nl && r.ok; ++k) {
            im.levels.emplace_back();
            uint64_t size = r.pod<uint64_t>();
            uint64_t offset = (uint64_t)(r.p - bytes.data());
            if (size > (uint64_t)(r.end - r.p)) r.ok = false;
            if (!r.ok) break;
            im.offsets.push_back(offset);
            im.sizes.push_back(size);
            if (std::max(im.w >> k, im.h >> k) <= kStreamFloor) im.levels.back().assign(r.p, r.p + size);
            r.p += size;
        }
        pm.images.push_back(std::move(im));
    }
    if (r.pod<uint8_t>()) data.skin = readSkin(r);
    data.images.resize(pm.images.size()); // (the sources are not needed any more)
    return r.ok;
}

namespace {

// Optimize for the GPU vertex cache and build a LOD chain with meshoptimizer.
ProcessedPart processPart(PartData& in) {
    ProcessedPart out;
    if (in.vertices.empty() || in.indices.size() < 3) {
        out.lods.push_back({0, 0, 0});
        return out;
    }
    size_t vcount = in.vertices.size();
    std::vector<uint32_t> lod0(in.indices.size());
    meshopt_optimizeVertexCache(lod0.data(), in.indices.data(), in.indices.size(), vcount);
    // Reorder vertices for fetch locality; the skin stream follows the same order.
    std::vector<uint32_t> remap(vcount);
    size_t used = meshopt_optimizeVertexFetchRemap(remap.data(), lod0.data(), lod0.size(), vcount);
    meshopt_remapIndexBuffer(lod0.data(), lod0.data(), lod0.size(), remap.data());
    out.vertices.resize(vcount);
    meshopt_remapVertexBuffer(out.vertices.data(), in.vertices.data(), vcount, sizeof(Vertex), remap.data());
    out.vertices.resize(used);
    if (in.skin.size() == vcount) {
        out.skin.resize(vcount);
        meshopt_remapVertexBuffer(out.skin.data(), in.skin.data(), vcount, sizeof(SkinVertex), remap.data());
        out.skin.resize(used);
    }

    float3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (auto& v : out.vertices) {
        float3 p{v.pos[0], v.pos[1], v.pos[2]};
        lo = min(lo, p);
        hi = max(hi, p);
    }
    out.center = (lo + hi) * 0.5f;
    for (auto& v : out.vertices)
        out.radius = std::max(out.radius, length(float3{v.pos[0], v.pos[1], v.pos[2]} - out.center));

    // UV density: part-local length per UV unit, the median over the surface (weighted by area, so slivers such as
    // bevels don't decide it). Texture streaming turns it into screen pixels per texel.
    {
        std::vector<std::pair<float, float>> ratios; // (area / uv area, area)
        float totalArea = 0;
        ratios.reserve(lod0.size() / 3);
        for (size_t i = 0; i + 2 < lod0.size(); i += 3) {
            const Vertex &a = out.vertices[lod0[i]], &b = out.vertices[lod0[i + 1]], &c = out.vertices[lod0[i + 2]];
            float3 e1{b.pos[0] - a.pos[0], b.pos[1] - a.pos[1], b.pos[2] - a.pos[2]};
            float3 e2{c.pos[0] - a.pos[0], c.pos[1] - a.pos[1], c.pos[2] - a.pos[2]};
            float area = length(cross(e1, e2));
            float uvArea = std::abs((b.uv[0] - a.uv[0]) * (c.uv[1] - a.uv[1]) - (c.uv[0] - a.uv[0]) * (b.uv[1] - a.uv[1]));
            if (area > 1e-10f && uvArea > 1e-10f) ratios.push_back({area / uvArea, area}), totalArea += area;
        }
        std::sort(ratios.begin(), ratios.end());
        float acc = 0;
        for (auto& [ratio, area] : ratios)
            if ((acc += area) >= totalArea * 0.5f) {
                out.uvMeters = std::sqrt(ratio);
                break;
            }
    }
    out.lods.push_back({0, (uint32_t)lod0.size(), 0});
    out.indices = lod0;
    float scale = meshopt_simplifyScale(out.vertices[0].pos, out.vertices.size(), sizeof(Vertex));
    std::vector<uint32_t> prev = lod0;
    while (out.lods.size() < 4 && prev.size() > 300) {
        size_t target = (prev.size() / 2) / 3 * 3;
        std::vector<uint32_t> lod(prev.size());
        float err = 0;
        size_t n = meshopt_simplify(lod.data(), prev.data(), prev.size(), out.vertices[0].pos, out.vertices.size(),
                                    sizeof(Vertex), target, 0.05f, 0, &err);
        if (n == 0 || n > prev.size() * 85 / 100) break; // not simplifying meaningfully any more
        lod.resize(n);
        meshopt_optimizeVertexCache(lod.data(), lod.data(), n, out.vertices.size());
        out.lods.push_back({(uint32_t)out.indices.size(), (uint32_t)n, err * scale});
        out.indices.insert(out.indices.end(), lod.begin(), lod.end());
        prev = std::move(lod);
    }
    return out;
}

} // namespace

Assets::Assets(rhi::Device* device, fs::path projectDir) : device_(device), projectDir_(std::move(projectDir)) {
    g_bcTextures = device_->info().bcTextures;
    streamer_ = std::make_unique<TextureStreamer>(device_);
    uint8_t white[4] = {255, 255, 255, 255}, normal[4] = {128, 128, 255, 255};
    white_ = device_->createTexture({.width = 1, .height = 1, .format = rhi::Format::RGBA8_UNORM, .label = "white"});
    device_->uploadTexture(white_, white);
    flatNormal_ = device_->createTexture({.width = 1, .height = 1, .format = rhi::Format::RGBA8_UNORM, .label = "flat_normal"});
    device_->uploadTexture(flatNormal_, normal);
    sampler_ = device_->createSampler({});
    for (int k = 0; k < 3; ++k) primitives_[k] = upload(makePrimitive(k), "primitive");
}

Assets::~Assets() {
    for (auto& [_, e] : models_) release(*e.model);
    for (auto& p : primitives_) release(*p);
    device_->destroyTexture(white_);
    device_->destroyTexture(flatNormal_);
}

bool Assets::isAssetFile(const fs::path& file) {
    static const char* exts[] = {".glb", ".gltf", ".bin", ".fbx", ".obj", ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".hdr"};
    std::string e = file.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    return std::find(std::begin(exts), std::end(exts), e) != std::end(exts);
}

const Model* Assets::model(const std::string& rel) {
    auto it = models_.find(rel);
    if (it != models_.end()) return it->second.model.get();
    fs::path abs = projectDir_ / rel;
    auto m = load(abs, rel);
    const Model* ptr = m.get();
    models_[rel] = {abs, std::move(m)};
    ++generation_;
    return ptr;
}

fs::path Assets::cookedPath(const std::string& rel) { return cook::dir() / "models" / (cook::flatName(rel) + ".model"); }

std::unique_ptr<Model> Assets::load(const fs::path& abs, const std::string& rel) {
    auto t0 = std::chrono::steady_clock::now();
    if (cook::enabled()) { // the cooked copy, when nothing it was made from has changed
        PreparedModel pm;
        if (readCooked(cookedPath(rel), pm)) {
            auto m = finish(pm, rel);
            m->path = rel;
            m->cooked = true;
            m->loadMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++cookedLoads_;
            log::info("assets", "loaded {} (cooked): {} parts, {} triangles, {} textures, {:.1f} MB in {:.0f} ms", rel,
                      m->parts.size(), m->triangles, m->textures.size(), m->gpuBytes / 1048576.0, m->loadMs);
            return m;
        }
    }
    ModelData data;
    std::string err;
    std::string ext = abs.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    std::error_code ec;
    bool ok = false;
    if (!fs::exists(abs, ec)) err = "file not found (paths are relative to the project folder)";
    else if (ext == ".glb" || ext == ".gltf") ok = importGltf(abs, data, err);
    else if (ext == ".fbx" || ext == ".obj") ok = importFbx(abs, data, err);
    else err = "unsupported model format '" + ext + "' (supported: .glb .gltf .fbx .obj)";

    if (!ok) {
        log::write(log::Level::Error, "assets", "cannot load model: " + err, rel);
        auto m = std::make_unique<Model>();
        m->path = rel;
        m->error = err;
        return m;
    }
    for (auto& w : data.warnings) log::write(log::Level::Warn, "assets", w, rel);
    // What it is made from: the file, its external images and (.gltf) its buffers.
    std::vector<cook::Stamp> deps{cook::stamp(abs)};
    for (auto& img : data.images)
        if (!img.file.empty()) deps.push_back(cook::stamp(img.file.is_absolute() ? img.file : abs.parent_path() / img.file));
    if (ext == ".gltf")
        for (auto& e : fs::directory_iterator(abs.parent_path(), ec))
            if (e.path().extension() == ".bin") deps.push_back(cook::stamp(e.path()));
    auto pm = prepare(std::move(data));
    bool wrote = cook::enabled() && writeCooked(cookedPath(rel), deps, *pm);
    if (wrote) ++cookedWrites_;
    if (wrote && !pm->images.empty()) { // load what was just written, so its textures stream like any cooked model
        auto again = std::make_shared<PreparedModel>();
        if (readCooked(cookedPath(rel), *again)) pm = again;
    }
    auto m = finish(*pm, rel);
    m->path = rel;
    m->loadMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    log::info("assets", "loaded {}: {} parts, {} triangles, {} textures, {:.1f} MB in {:.0f} ms{}", rel, m->parts.size(),
              m->triangles, m->textures.size(), m->gpuBytes / 1048576.0, m->loadMs, wrote ? " (cooked it)" : "");
    return m;
}

std::shared_ptr<PreparedModel> Assets::prepare(ModelData&& in, bool cpuCopies) {
    auto pm = std::make_shared<PreparedModel>();
    pm->cpuCopies = cpuCopies;
    pm->data = std::move(in);
    ModelData& data = pm->data;
    // Mesh processing and image decoding in parallel on the job system.
    std::vector<ProcessedPart>& parts = pm->parts;
    parts.resize(data.parts.size());
    jobs::parallelFor(data.parts.size(), [&](size_t i) { parts[i] = processPart(data.parts[i]); }, 1);
    if (data.skin && data.skin->bonePoints.empty()) { // for ragdolls: which vertices each joint carries
        std::vector<std::vector<float3>> pts(data.skin->joints.size());
        for (const ProcessedPart& p : parts)
            for (size_t v = 0; v < p.skin.size() && v < p.vertices.size(); ++v) {
                const SkinVertex& sv = p.skin[v];
                int best = 0;
                for (int k = 1; k < 4; ++k)
                    if (sv.weights[k] > sv.weights[best]) best = k;
                if (sv.weights[best] == 0 || sv.joints[best] >= pts.size()) continue;
                const float* pos = p.vertices[v].pos;
                pts[sv.joints[best]].push_back({pos[0], pos[1], pos[2]});
            }
        for (auto& v : pts) // thin evenly to at most kBonePoints
            if (v.size() > kBonePoints) {
                std::vector<float3> keep;
                keep.reserve(kBonePoints);
                for (uint32_t i = 0; i < kBonePoints; ++i) keep.push_back(v[(size_t)i * v.size() / kBonePoints]);
                v.swap(keep);
            }
        data.skin->bonePoints = std::move(pts);
    }
    // What each image is used for decides its mips and compression.
    std::vector<TexUse> use(data.images.size(), TexUse::Data);
    for (const MaterialData& m : data.materials) {
        auto mark = [&](uint32_t i, TexUse u) {
            if (i < use.size() && (use[i] == TexUse::Data || u == TexUse::Color)) use[i] = u;
        };
        mark(m.normalImage, TexUse::Normal);
        mark(m.baseColorImage, TexUse::Color);
        mark(m.emissiveImage, TexUse::Color);
    }
    pm->images.resize(data.images.size());
    bool bc = g_bcTextures;
    jobs::parallelFor(data.images.size(), [&](size_t i) { pm->images[i] = buildImage(data.images[i], use[i], bc); }, 1);
    return pm;
}

std::unique_ptr<Model> Assets::upload(ModelData&& data, const std::string& name) {
    return finish(*prepare(std::move(data)), name);
}

std::unique_ptr<Model> Assets::finish(PreparedModel& pm, const std::string& name) {
    static std::atomic<uint64_t> nextSerial{1};
    auto m = std::make_unique<Model>();
    m->serial = nextSerial++;
    ModelData& data = pm.data;
    std::vector<ProcessedPart>& parts = pm.parts;
    std::vector<ReadyImage>& images = pm.images;

    // Concatenate parts into one vertex and one index buffer.
    std::vector<Vertex> vertices;
    std::vector<SkinVertex> skinVerts;
    std::vector<uint32_t> indices;
    for (size_t i = 0; i < parts.size(); ++i) {
        MeshPart mp;
        mp.baseVertex = (int32_t)vertices.size();
        mp.skinned = data.skin && !parts[i].skin.empty();
        if (data.skin) { // rigid parts get zero weights (the shader leaves them alone)
            if (mp.skinned) skinVerts.insert(skinVerts.end(), parts[i].skin.begin(), parts[i].skin.end());
            else skinVerts.resize(skinVerts.size() + parts[i].vertices.size());
        }
        mp.material = data.parts[i].material;
        mp.center = parts[i].center;
        mp.radius = parts[i].radius;
        mp.uvMeters = parts[i].uvMeters;
        for (auto l : parts[i].lods) {
            l.firstIndex += (uint32_t)indices.size();
            mp.lods.push_back(l);
        }
        vertices.insert(vertices.end(), parts[i].vertices.begin(), parts[i].vertices.end());
        indices.insert(indices.end(), parts[i].indices.begin(), parts[i].indices.end());
        m->parts.push_back(std::move(mp));
    }
    m->vertexBuffer = device_->createBuffer({vertices.size() * sizeof(Vertex), vertices.data(), "vertices"});
    m->indexBuffer = device_->createBuffer({indices.size() * 4, indices.data(), "indices"});
    m->gpuBytes = vertices.size() * sizeof(Vertex) + indices.size() * 4;
    if (data.skin && !skinVerts.empty()) {
        m->skinBuffer = device_->createBuffer({skinVerts.size() * sizeof(SkinVertex), skinVerts.data(), "skin"});
        m->gpuBytes += skinVerts.size() * sizeof(SkinVertex);
        m->skin = data.skin;
    }
    m->nodes = std::move(data.nodes);
    for (auto& n : m->nodes) m->triangles += m->parts[n.part].lods[0].indexCount / 3;
    m->boundsMin = {1e30f, 1e30f, 1e30f};
    m->boundsMax = {-1e30f, -1e30f, -1e30f};
    for (const NodeData& n : m->nodes) {
        const ProcessedPart& p = parts[n.part];
        uint32_t base = (uint32_t)m->collisionVerts.size();
        for (const Vertex& v : p.vertices) {
            float3 w = n.local.transformPoint({v.pos[0], v.pos[1], v.pos[2]});
            if (pm.cpuCopies) m->collisionVerts.push_back(w);
            m->boundsMin = min(m->boundsMin, w);
            m->boundsMax = max(m->boundsMax, w);
        }
        if (!pm.cpuCopies) continue;
        const LodRange& l0 = p.lods[0];
        for (uint32_t i = 0; i < l0.indexCount; ++i) m->collisionIndices.push_back(base + p.indices[l0.firstIndex + i]);
    }
    if (m->boundsMin.x > m->boundsMax.x) m->boundsMin = m->boundsMax = {};

    // Coarsest LOD per material, model space, for HLOD proxies.
    if (pm.cpuCopies) {
        auto proxy = std::make_shared<std::vector<PartData>>();
        for (const NodeData& n : m->nodes) {
            const ProcessedPart& p = parts[n.part];
            if (p.lods.empty() || p.lods.back().indexCount == 0) continue;
            uint32_t mat = data.parts[n.part].material;
            PartData* dst = nullptr;
            for (auto& d : *proxy)
                if (d.material == mat) dst = &d;
            if (!dst) {
                proxy->push_back({});
                dst = &proxy->back();
                dst->material = mat;
            }
            float4x4 nm = transpose(inverse(n.local));
            uint32_t base = (uint32_t)dst->vertices.size();
            for (const Vertex& v : p.vertices) {
                Vertex o = v;
                float3 w = n.local.transformPoint({v.pos[0], v.pos[1], v.pos[2]});
                float3 nn = normalize(nm.transformDir({v.normal[0], v.normal[1], v.normal[2]}));
                o.pos[0] = w.x, o.pos[1] = w.y, o.pos[2] = w.z;
                o.normal[0] = nn.x, o.normal[1] = nn.y, o.normal[2] = nn.z;
                o.tangent[3] = 0;
                dst->vertices.push_back(o);
            }
            if (data.skin) { // skin weights stay parallel to the vertices (zero = rigid), for skinned ray tracing
                if (p.skin.size() == p.vertices.size()) dst->skin.insert(dst->skin.end(), p.skin.begin(), p.skin.end());
                else dst->skin.resize(dst->vertices.size());
            }
            const LodRange& l = p.lods.back();
            for (uint32_t i = 0; i < l.indexCount; ++i) dst->indices.push_back(base + p.indices[l.firstIndex + i]);
        }
        m->proxyGeometry = std::move(proxy);
    }

    // Textures. Cooked ones stream (each material gets a slot the renderer reports screen size for); the rest are
    // uploaded whole.
    std::vector<uint32_t> imageSlot(images.size(), 0), materialSlot(data.materials.size(), 0);
    for (size_t mi = 0; mi < data.materials.size(); ++mi) {
        const MaterialData& md = data.materials[mi];
        for (uint32_t i : {md.baseColorImage, md.metalRoughImage, md.normalImage, md.emissiveImage, md.occlusionImage}) {
            if (i >= images.size() || images[i].file.empty()) continue;
            if (!materialSlot[mi]) materialSlot[mi] = streamer_->newSlot();
            if (!imageSlot[i]) imageSlot[i] = materialSlot[mi];
        }
    }
    std::vector<rhi::TextureHandle> imageTex(images.size());
    std::vector<float3> imageMean(images.size(), float3{1, 1, 1});
    for (size_t i = 0; i < images.size(); ++i) {
        ReadyImage& img = images[i];
        if (img.levels.empty()) {
            log::write(log::Level::Warn, "assets", img.error, name);
            continue;
        }
        imageMean[i] = img.mean;
        imageTex[i] = streamer_->add(img, imageSlot[i], "model texture");
        if (!imageTex[i]) {
            imageTex[i] = device_->createTexture({.width = img.w, .height = img.h, .format = img.format,
                                                  .mipLevels = (uint32_t)img.levels.size(), .label = "model texture"});
            for (uint32_t l = 0; l < img.levels.size(); ++l)
                device_->uploadTextureLevel(imageTex[i], l, img.levels[l].data(), img.levels[l].size());
            m->gpuBytes += img.bytes();
            m->textureBytes += img.bytes();
        }
        m->textures.push_back(imageTex[i]);
    }
    auto tex = [&](uint32_t image) { return image < imageTex.size() ? imageTex[image] : rhi::TextureHandle{}; };
    for (auto& md : data.materials) {
        GpuMaterial g;
        g.params = md;
        g.baseColor = tex(md.baseColorImage);
        if (md.baseColorImage < imageMean.size()) g.averageColor = imageMean[md.baseColorImage];
        g.metalRough = tex(md.metalRoughImage);
        g.normal = tex(md.normalImage);
        g.emissive = tex(md.emissiveImage);
        g.occlusion = tex(md.occlusionImage);
        g.stream = materialSlot[m->materials.size()];
        m->materials.push_back(g);
    }
    return m;
}

const Model* Assets::setGenerated(const std::string& name, ModelData&& data, const std::vector<GpuMaterial>* materials) {
    return setGenerated(name, *prepare(std::move(data)), materials);
}

const Model* Assets::setGenerated(const std::string& name, PreparedModel& prepared, const std::vector<GpuMaterial>* materials) {
    auto m = finish(prepared, name);
    m->path = name;
    if (materials) m->materials = *materials;
    auto it = models_.find(name);
    if (it != models_.end()) release(*it->second.model);
    const Model* ptr = m.get();
    models_[name] = {fs::path(), std::move(m)};
    ++generation_;
    return ptr;
}

void Assets::dropGenerated(const std::string& prefix) {
    for (auto it = models_.begin(); it != models_.end();) {
        if (it->first.rfind(prefix, 0) == 0) {
            release(*it->second.model);
            it = models_.erase(it);
            ++generation_;
        } else {
            ++it;
        }
    }
}

void Assets::release(Model& m) {
    if (m.vertexBuffer) device_->destroyBuffer(m.vertexBuffer);
    if (m.indexBuffer) device_->destroyBuffer(m.indexBuffer);
    if (m.skinBuffer) device_->destroyBuffer(m.skinBuffer);
    for (auto t : m.textures) {
        streamer_->forget(t);
        device_->destroyTexture(t);
    }
    m = Model{};
}

bool Assets::onFileChanged(const fs::path& file) {
    // A changed model, buffer or texture reloads every model in the same folder (cheap and always correct).
    bool any = false;
    for (auto& [rel, e] : models_) {
        std::error_code ec;
        if (e.source.empty() || !fs::equivalent(e.source.parent_path(), file.parent_path(), ec)) continue;
        release(*e.model);
        e.model = load(e.source, rel);
        ++generation_;
        any = true;
    }
    return any;
}

std::string Assets::summary() const {
    size_t failed = 0, textures = 0;
    uint64_t bytes = 0;
    std::string firstFail;
    for (auto& [rel, e] : models_) {
        if (!e.model->error.empty()) {
            if (failed++ == 0) firstFail = rel;
        }
        textures += e.model->textures.size();
        bytes += e.model->gpuBytes;
    }
    std::string s = std::format("{} model(s)", models_.size());
    if (failed) s += std::format(" ({} failed: {})", failed, firstFail);
    if (cook::enabled()) s += std::format(" | cook: {} loaded cooked, {} cooked now", cookedLoads_, cookedWrites_);
    if (!streamer_->info().empty()) s += " | textures " + streamer_->status();
    s += std::format(", {} textures, {:.1f} MB", textures, bytes / 1048576.0);
    return s;
}

std::vector<const Model*> Assets::models() const {
    std::vector<const Model*> out;
    for (auto& [_, e] : models_) out.push_back(e.model.get());
    return out;
}

} // namespace kairn
