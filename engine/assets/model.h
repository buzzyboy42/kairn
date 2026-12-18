#pragma once
// Model data: CPU-side import results (ModelData) and GPU-resident models (Model).
#include "core/math.h"
#include "rhi/rhi.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace kairn {

// Must match `Vertex` in shaders/mesh.slang (48 bytes, tightly packed).
struct Vertex {
    float pos[3];
    float normal[3];
    float uv[2];
    float tangent[4]; // xyz + handedness in w; w == 0 means "no tangent" (shader derives one)
};
static_assert(sizeof(Vertex) == 48);

constexpr uint32_t kNoImage = ~0u;

// Skinning: per-vertex joints and weights, parallel to the vertices. Must match `uint4` in mesh.slang buffer 6:
// x = joints 0 | 1 << 16, y = joints 2 | 3 << 16, z = weights as unorm8 x 4, w unused.
struct SkinVertex {
    uint16_t joints[4] = {0, 0, 0, 0};
    uint8_t weights[4] = {0, 0, 0, 0}; // sum to 255
    uint32_t pad = 0;
};
static_assert(sizeof(SkinVertex) == 16);

// A skeleton joint. Parents come before their children.
struct Joint {
    std::string name;
    int32_t parent = -1;     // -1 = a root joint
    float4x4 base;           // roots only: model-space transform of the node above the root (e.g. an armature)
    float4x4 inverseBind;    // model space at bind pose -> joint space
    float3 t;                // rest pose (local to the parent joint)
    quat r;
    float3 s{1, 1, 1};
};

// One animated property of one joint: keyframe times (s) and values (xyz or a quaternion xyzw).
struct AnimChannel {
    uint32_t joint = 0;
    enum Path : uint8_t { Translation, Rotation, Scale } path = Translation;
    bool step = false;       // step interpolation (else linear; cubic splines are sampled linearly)
    std::vector<float> times;
    std::vector<float4> values;
};

struct AnimClip {
    std::string name;
    float duration = 0;      // seconds
    std::vector<AnimChannel> channels;
};

// A skinned model's skeleton and animation clips (shared, read-only once loaded).
struct SkinData {
    std::vector<Joint> joints;
    std::vector<AnimClip> clips;
    // Per joint: bind-pose model-space positions of the vertices that follow it most (at most kBonePoints, spread
    // over the mesh). Ragdolls fit their body shapes to these (engine/anim/ragdoll.cpp).
    std::vector<std::vector<float3>> bonePoints;
    int clipIndex(std::string_view name) const {
        for (size_t i = 0; i < clips.size(); ++i)
            if (clips[i].name == name) return (int)i;
        return -1;
    }
};
constexpr uint32_t kMaxJoints = 256;
constexpr uint32_t kBonePoints = 512;

// ---------- import output ----------

struct ImageSource {
    std::filesystem::path file;  // external file, or
    std::vector<uint8_t> bytes;  // embedded encoded image (PNG/JPEG)
    bool srgb = false;           // set from usage (base color, emissive)
};

struct MaterialData {
    float4 baseColor{1, 1, 1, 1};
    float metallic = 1, roughness = 1;
    float3 emissive;
    float normalScale = 1, occlusionStrength = 1;
    float alphaCutoff = 0; // 0 = opaque
    bool doubleSided = false;
    // Procedural shading in mesh.slang (generated geometry): 0 none, 1 asphalt road, 2 dirt road, 3 facade,
    // 4 flat roof, 5 tiled roof. With a procedural mode, normalScale carries its parameter (roads: half width).
    float shading = 0;
    uint32_t baseColorImage = kNoImage, metalRoughImage = kNoImage, normalImage = kNoImage,
             emissiveImage = kNoImage, occlusionImage = kNoImage;
};

struct PartData {
    std::vector<Vertex> vertices;
    std::vector<SkinVertex> skin; // empty = rigid; else one per vertex (positions are in bind-pose model space)
    std::vector<uint32_t> indices;
    uint32_t material = 0;
};

struct NodeData {
    uint32_t part;
    float4x4 local; // part space → model space
};

struct ModelData {
    std::vector<PartData> parts;
    std::vector<NodeData> nodes;
    std::vector<MaterialData> materials;
    std::vector<ImageSource> images;
    std::shared_ptr<SkinData> skin; // null = not skinned
    std::vector<std::string> warnings;
};

bool importGltf(const std::filesystem::path& file, ModelData& out, std::string& error);
bool importFbx(const std::filesystem::path& file, ModelData& out, std::string& error);
ModelData makePrimitive(int kind); // PrimitiveKind as int: 0 cube, 1 sphere, 2 plane

// Fill missing normals (area-weighted) for a part. Used by importers.
void generateNormals(PartData& part);

// ---------- GPU-resident ----------

struct LodRange {
    uint32_t firstIndex = 0, indexCount = 0;
    float error = 0; // geometric error in part-local units (0 for LOD 0)
};

struct MeshPart {
    std::vector<LodRange> lods; // lods[0] = full detail
    bool skinned = false;       // vertices follow the skeleton (bounds are the bind pose)
    int32_t baseVertex = 0;
    uint32_t material = 0;
    float3 center;             // bounding sphere, part-local
    float radius = 0;
    float uvMeters = 0;        // part-local length covered by one UV unit (median over triangles; 0 = no UVs)
};

struct GpuMaterial {
    MaterialData params;
    float3 averageColor{1, 1, 1}; // linear mean of the base color texture (1 without one): GI bounce color
    rhi::TextureHandle baseColor, metalRough, normal, emissive, occlusion; // 0 = use default
    uint32_t stream = 0; // texture streaming slot (its textures load mips by screen size); 0 = not streamed
};

struct Model {
    uint64_t serial = 0;      // unique per load (a reloaded model at the same address gets a new one)
    std::string path;
    std::string error;        // non-empty if the load failed
    rhi::BufferHandle vertexBuffer, indexBuffer;
    rhi::BufferHandle skinBuffer;   // SkinVertex per vertex (zero weights on rigid parts); none if not skinned
    std::shared_ptr<const SkinData> skin; // skeleton and clips; null if not skinned
    std::vector<MeshPart> parts;
    std::vector<NodeData> nodes;
    std::vector<GpuMaterial> materials;
    std::vector<rhi::TextureHandle> textures; // owned
    uint64_t triangles = 0;   // LOD 0, all nodes
    // CPU copy of the coarsest LOD in model space, grouped by material (HLOD proxies merge these on worker threads).
    std::shared_ptr<const std::vector<PartData>> proxyGeometry;
    // CPU copy of LOD 0 in model space (every node), for physics shapes.
    std::vector<float3> collisionVerts;
    std::vector<uint32_t> collisionIndices;
    float3 boundsMin, boundsMax;
    uint64_t gpuBytes = 0;
    uint64_t textureBytes = 0; // of gpuBytes
    float loadMs = 0;
    bool cooked = false;      // loaded from the cook cache
};

} // namespace kairn
