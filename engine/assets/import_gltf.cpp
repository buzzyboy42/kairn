// glTF 2.0 (.gltf / .glb) import via fastgltf.
#include "assets/model.h"

#include <fastgltf/core.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>

namespace fs = std::filesystem;

namespace kairn {
namespace {

std::vector<uint8_t> bytesOf(const fastgltf::Asset& a, const fastgltf::sources::BufferView& bv) {
    std::vector<uint8_t> out;
    const auto& view = a.bufferViews[bv.bufferViewIndex];
    const auto& buf = a.buffers[view.bufferIndex];
    std::visit(fastgltf::visitor{
                   [&](const fastgltf::sources::Array& arr) {
                       auto* p = (const uint8_t*)arr.bytes.data() + view.byteOffset;
                       out.assign(p, p + view.byteLength);
                   },
                   [](const auto&) {}},
               buf.data);
    return out;
}

} // namespace

bool importGltf(const fs::path& file, ModelData& out, std::string& error) {
    auto data = fastgltf::GltfDataBuffer::FromPath(file);
    if (data.error() != fastgltf::Error::None) {
        error = std::format("cannot read file: {}", fastgltf::getErrorMessage(data.error()));
        return false;
    }
    fastgltf::Parser parser(fastgltf::Extensions::KHR_materials_emissive_strength |
                            fastgltf::Extensions::KHR_texture_transform | fastgltf::Extensions::KHR_mesh_quantization);
    auto loaded = parser.loadGltf(data.get(), file.parent_path(),
                                  fastgltf::Options::LoadExternalBuffers | fastgltf::Options::GenerateMeshIndices |
                                      fastgltf::Options::DecomposeNodeMatrices);
    if (loaded.error() != fastgltf::Error::None) {
        error = std::format("glTF parse error: {}", fastgltf::getErrorMessage(loaded.error()));
        return false;
    }
    fastgltf::Asset& a = loaded.get();

    // Images.
    for (auto& img : a.images) {
        ImageSource src;
        std::visit(fastgltf::visitor{
                       [&](const fastgltf::sources::URI& uri) { src.file = file.parent_path() / uri.uri->fspath(); },
                       [&](const fastgltf::sources::Array& arr) {
                           src.bytes.assign((const uint8_t*)arr.bytes.data(),
                                            (const uint8_t*)arr.bytes.data() + arr.bytes.size());
                       },
                       [&](const fastgltf::sources::BufferView& bv) { src.bytes = bytesOf(a, bv); },
                       [&](const auto&) { out.warnings.push_back("image '" + std::string(img.name) + "' has an unsupported source"); }},
                   img.data);
        out.images.push_back(std::move(src));
    }
    auto imageOf = [&](size_t textureIndex, bool srgb) -> uint32_t {
        if (textureIndex >= a.textures.size() || !a.textures[textureIndex].imageIndex) return kNoImage;
        uint32_t img = (uint32_t)*a.textures[textureIndex].imageIndex;
        if (srgb) out.images[img].srgb = true;
        return img;
    };

    // Materials.
    for (auto& m : a.materials) {
        MaterialData md;
        auto& f = m.pbrData.baseColorFactor;
        md.baseColor = {f[0], f[1], f[2], f[3]};
        md.metallic = m.pbrData.metallicFactor;
        md.roughness = m.pbrData.roughnessFactor;
        md.emissive = float3{m.emissiveFactor[0], m.emissiveFactor[1], m.emissiveFactor[2]} * m.emissiveStrength;
        md.doubleSided = m.doubleSided;
        if (m.alphaMode == fastgltf::AlphaMode::Mask) md.alphaCutoff = m.alphaCutoff;
        else if (m.alphaMode == fastgltf::AlphaMode::Blend) md.alphaCutoff = 0.5f; // proper blending comes later
        if (m.pbrData.baseColorTexture) md.baseColorImage = imageOf(m.pbrData.baseColorTexture->textureIndex, true);
        if (m.pbrData.metallicRoughnessTexture)
            md.metalRoughImage = imageOf(m.pbrData.metallicRoughnessTexture->textureIndex, false);
        if (m.normalTexture) {
            md.normalImage = imageOf(m.normalTexture->textureIndex, false);
            md.normalScale = m.normalTexture->scale;
        }
        if (m.occlusionTexture) {
            md.occlusionImage = imageOf(m.occlusionTexture->textureIndex, false);
            md.occlusionStrength = m.occlusionTexture->strength;
        }
        if (m.emissiveTexture) md.emissiveImage = imageOf(m.emissiveTexture->textureIndex, true);
        out.materials.push_back(md);
    }
    uint32_t defaultMaterial = (uint32_t)out.materials.size();
    out.materials.push_back(MaterialData{.metallic = 0, .roughness = 0.6f});

    // Meshes → parts.
    std::vector<std::vector<uint32_t>> meshParts(a.meshes.size());
    for (size_t mi = 0; mi < a.meshes.size(); ++mi) {
        for (auto& prim : a.meshes[mi].primitives) {
            if (prim.type != fastgltf::PrimitiveType::Triangles) {
                out.warnings.push_back("skipped a non-triangle primitive in mesh '" + std::string(a.meshes[mi].name) + "'");
                continue;
            }
            auto posIt = prim.findAttribute("POSITION");
            if (posIt == prim.attributes.end()) continue;
            PartData part;
            const auto& posAcc = a.accessors[posIt->accessorIndex];
            part.vertices.resize(posAcc.count, Vertex{});
            fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(a, posAcc, [&](fastgltf::math::fvec3 v, size_t i) {
                part.vertices[i].pos[0] = v[0];
                part.vertices[i].pos[1] = v[1];
                part.vertices[i].pos[2] = v[2];
            });
            bool hasNormals = false;
            if (auto it = prim.findAttribute("NORMAL"); it != prim.attributes.end()) {
                hasNormals = true;
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(
                    a, a.accessors[it->accessorIndex], [&](fastgltf::math::fvec3 v, size_t i) {
                        std::memcpy(part.vertices[i].normal, &v[0], 12);
                    });
            }
            if (auto it = prim.findAttribute("TEXCOORD_0"); it != prim.attributes.end()) {
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec2>(
                    a, a.accessors[it->accessorIndex], [&](fastgltf::math::fvec2 v, size_t i) {
                        part.vertices[i].uv[0] = v[0];
                        part.vertices[i].uv[1] = v[1];
                    });
            }
            if (auto it = prim.findAttribute("TANGENT"); it != prim.attributes.end()) {
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(
                    a, a.accessors[it->accessorIndex], [&](fastgltf::math::fvec4 v, size_t i) {
                        std::memcpy(part.vertices[i].tangent, &v[0], 16);
                    });
            }
            // Skin attributes: joint indices into the skin's joint list (remapped to the skeleton below).
            auto jIt = prim.findAttribute("JOINTS_0"), wIt = prim.findAttribute("WEIGHTS_0");
            if (jIt != prim.attributes.end() && wIt != prim.attributes.end()) {
                part.skin.resize(part.vertices.size());
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(
                    a, a.accessors[jIt->accessorIndex], [&](fastgltf::math::fvec4 v, size_t i) {
                        for (int k = 0; k < 4; ++k) part.skin[i].joints[k] = (uint16_t)std::lround(v[k]);
                    });
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(
                    a, a.accessors[wIt->accessorIndex], [&](fastgltf::math::fvec4 v, size_t i) {
                        float sum = std::max(v[0] + v[1] + v[2] + v[3], 1e-6f);
                        int total = 0;
                        for (int k = 0; k < 4; ++k) {
                            part.skin[i].weights[k] = (uint8_t)std::lround(std::clamp(v[k] / sum, 0.f, 1.f) * 255.f);
                            total += part.skin[i].weights[k];
                        }
                        part.skin[i].weights[0] = (uint8_t)std::clamp(part.skin[i].weights[0] + 255 - total, 0, 255);
                    });
            }
            fastgltf::iterateAccessor<std::uint32_t>(a, a.accessors[*prim.indicesAccessor],
                                                     [&](std::uint32_t idx) { part.indices.push_back(idx); });
            if (!hasNormals) generateNormals(part);
            part.material = prim.materialIndex ? (uint32_t)*prim.materialIndex : defaultMaterial;
            meshParts[mi].push_back((uint32_t)out.parts.size());
            out.parts.push_back(std::move(part));
        }
    }

    // Scene graph: each node's model-space matrix and parent.
    auto toF = [](const fastgltf::math::fmat4x4& m) {
        float4x4 r;
        std::memcpy(&r.m[0][0], m.data(), 64);
        return r;
    };
    auto localOf = [&](const fastgltf::Node& n) { return toF(fastgltf::getTransformMatrix(n)); };
    size_t nodeCount = a.nodes.size();
    std::vector<int> parentOf(nodeCount, -1);
    for (size_t n = 0; n < nodeCount; ++n)
        for (size_t c : a.nodes[n].children) parentOf[c] = (int)n;
    std::vector<float4x4> global(nodeCount);
    std::vector<bool> inScene(nodeCount, false);
    size_t scene = a.defaultScene.value_or(0);
    std::function<void(size_t, const float4x4&)> walk = [&](size_t n, const float4x4& parent) {
        global[n] = parent * localOf(a.nodes[n]);
        inScene[n] = true;
        for (size_t c : a.nodes[n].children) walk(c, global[n]);
    };
    if (scene < a.scenes.size())
        for (size_t root : a.scenes[scene].nodeIndices) walk(root, float4x4{});

    // Skeleton: the first skin's joints plus every animated node (so bone-parented and node-animated models move
    // too), and any node between two of them. Meshes under a joint follow it rigidly.
    std::vector<bool> isJoint(nodeCount, false);
    const fastgltf::Skin* skin0 = a.skins.empty() ? nullptr : &a.skins[0];
    if (a.skins.size() > 1) out.warnings.push_back(std::format("{} skins: only the first is used", a.skins.size()));
    if (skin0)
        for (size_t j : skin0->joints) isJoint[j] = true;
    for (auto& anim : a.animations)
        for (auto& ch : anim.channels)
            if (ch.nodeIndex && ch.path != fastgltf::AnimationPath::Weights) isJoint[*ch.nodeIndex] = true;
    for (size_t n = 0; n < nodeCount; ++n) {
        if (!isJoint[n]) continue;
        std::vector<int> path;
        for (int p = parentOf[n]; p >= 0; p = parentOf[p]) {
            if (isJoint[p]) {
                for (int q : path) isJoint[q] = true;
                break;
            }
            path.push_back(p);
        }
    }
    std::vector<int> jointOf(nodeCount, -1);
    std::vector<size_t> jointNode; // joint -> node
    std::vector<float4x4> skinIbm;
    if (skin0 && skin0->inverseBindMatrices) {
        fastgltf::iterateAccessor<fastgltf::math::fmat4x4>(
            a, a.accessors[*skin0->inverseBindMatrices], [&](fastgltf::math::fmat4x4 m) { skinIbm.push_back(toF(m)); });
    }
    bool anyJoint = std::find(isJoint.begin(), isJoint.end(), true) != isJoint.end();
    if (anyJoint) {
        auto skin = std::make_shared<SkinData>();
        // Parents before children: order by depth.
        std::vector<std::pair<int, size_t>> order;
        for (size_t n = 0; n < nodeCount; ++n)
            if (isJoint[n] && inScene[n]) {
                int depth = 0;
                for (int p = parentOf[n]; p >= 0; p = parentOf[p]) depth++;
                order.push_back({depth, n});
            }
        std::stable_sort(order.begin(), order.end(), [](auto& x, auto& y) { return x.first < y.first; });
        if (order.size() > kMaxJoints) {
            error = std::format("skeleton has {} joints (the limit is {})", order.size(), kMaxJoints);
            return false;
        }
        for (auto& [_, n] : order) {
            jointOf[n] = (int)skin->joints.size();
            jointNode.push_back(n);
            const fastgltf::Node& node = a.nodes[n];
            Joint j;
            j.name = std::string(node.name);
            int p = parentOf[n];
            j.parent = p >= 0 ? jointOf[p] : -1;
            if (j.parent < 0 && p >= 0) j.base = global[p];
            j.inverseBind = inverse(global[n]); // rest pose (the skin's own bind matrices below win)
            if (auto* trsv = std::get_if<fastgltf::TRS>(&node.transform)) {
                j.t = {trsv->translation[0], trsv->translation[1], trsv->translation[2]};
                j.r = {trsv->rotation[0], trsv->rotation[1], trsv->rotation[2], trsv->rotation[3]};
                j.s = {trsv->scale[0], trsv->scale[1], trsv->scale[2]};
            }
            skin->joints.push_back(j);
        }
        if (skin0)
            for (size_t k = 0; k < skin0->joints.size() && k < skinIbm.size(); ++k)
                if (int jj = jointOf[skin0->joints[k]]; jj >= 0) skin->joints[jj].inverseBind = skinIbm[k];

        // Clips.
        for (auto& anim : a.animations) {
            AnimClip clip;
            clip.name = anim.name.empty() ? std::format("clip{}", skin->clips.size()) : std::string(anim.name);
            for (auto& ch : anim.channels) {
                if (!ch.nodeIndex || ch.path == fastgltf::AnimationPath::Weights) continue;
                int jj = jointOf[*ch.nodeIndex];
                if (jj < 0) continue;
                const auto& smp = anim.samplers[ch.samplerIndex];
                AnimChannel c;
                c.joint = (uint32_t)jj;
                c.path = ch.path == fastgltf::AnimationPath::Translation ? AnimChannel::Translation
                         : ch.path == fastgltf::AnimationPath::Rotation  ? AnimChannel::Rotation
                                                                          : AnimChannel::Scale;
                c.step = smp.interpolation == fastgltf::AnimationInterpolation::Step;
                bool cubic = smp.interpolation == fastgltf::AnimationInterpolation::CubicSpline;
                fastgltf::iterateAccessor<float>(a, a.accessors[smp.inputAccessor], [&](float t) { c.times.push_back(t); });
                std::vector<float4> vals;
                if (c.path == AnimChannel::Rotation)
                    fastgltf::iterateAccessor<fastgltf::math::fvec4>(a, a.accessors[smp.outputAccessor], [&](fastgltf::math::fvec4 v) {
                        vals.push_back({v[0], v[1], v[2], v[3]});
                    });
                else
                    fastgltf::iterateAccessor<fastgltf::math::fvec3>(a, a.accessors[smp.outputAccessor], [&](fastgltf::math::fvec3 v) {
                        vals.push_back({v[0], v[1], v[2], 0});
                    });
                if (cubic) // in-tangent, value, out-tangent per key: keep the values
                    for (size_t k = 0; k * 3 + 1 < vals.size(); ++k) c.values.push_back(vals[k * 3 + 1]);
                else c.values = std::move(vals);
                if (c.times.empty() || c.values.size() < c.times.size()) continue;
                clip.duration = std::max(clip.duration, c.times.back());
                clip.channels.push_back(std::move(c));
            }
            if (!clip.channels.empty()) skin->clips.push_back(std::move(clip));
        }
        out.skin = std::move(skin);
    }

    // Draw nodes. Skinned meshes are drawn in model space (glTF ignores their node transform); meshes under a
    // joint become rigidly skinned to it.
    auto nearestJoint = [&](size_t n) {
        for (int p = (int)n; p >= 0; p = parentOf[p])
            if (jointOf[p] >= 0) return jointOf[p];
        return -1;
    };
    for (size_t n = 0; n < nodeCount; ++n) {
        const fastgltf::Node& node = a.nodes[n];
        if (!node.meshIndex || !inScene[n]) continue;
        int attach = out.skin ? nearestJoint(n) : -1;
        for (uint32_t p : meshParts[*node.meshIndex]) {
            bool hasSkin = !out.parts[p].skin.empty();
            if (out.skin && node.skinIndex && *node.skinIndex == 0 && hasSkin) {
                PartData part = out.parts[p]; // copy: the mesh may be drawn by several nodes
                for (auto& sv : part.skin)
                    for (int k = 0; k < 4; ++k) {
                        size_t local = sv.joints[k];
                        int jj = local < skin0->joints.size() ? jointOf[skin0->joints[local]] : -1;
                        if (jj < 0) sv.weights[k] = 0;
                        sv.joints[k] = (uint16_t)std::max(jj, 0);
                    }
                out.nodes.push_back({(uint32_t)out.parts.size(), float4x4{}});
                out.parts.push_back(std::move(part));
            } else if (attach >= 0) {
                // Rigid: bake the node's rest transform, then undo the joint's bind so skinning puts it back.
                PartData part = out.parts[p];
                const Joint& J = out.skin->joints[attach];
                // At rest, skinning applies global(J) * inverseBind(J); bake so that lands on global(n).
                float4x4 bake = inverse(global[jointNode[attach]] * J.inverseBind) * global[n];
                float4x4 nm = transpose(inverse(bake));
                for (auto& v : part.vertices) {
                    float3 w = bake.transformPoint({v.pos[0], v.pos[1], v.pos[2]});
                    float3 nn = normalize(nm.transformDir({v.normal[0], v.normal[1], v.normal[2]}));
                    float3 tt = bake.transformDir({v.tangent[0], v.tangent[1], v.tangent[2]});
                    if (length(tt) > 0) tt = normalize(tt);
                    v.pos[0] = w.x, v.pos[1] = w.y, v.pos[2] = w.z;
                    v.normal[0] = nn.x, v.normal[1] = nn.y, v.normal[2] = nn.z;
                    v.tangent[0] = tt.x, v.tangent[1] = tt.y, v.tangent[2] = tt.z;
                }
                part.skin.assign(part.vertices.size(), SkinVertex{{(uint16_t)attach, 0, 0, 0}, {255, 0, 0, 0}, 0});
                out.nodes.push_back({(uint32_t)out.parts.size(), float4x4{}});
                out.parts.push_back(std::move(part));
            } else {
                PartData& part = out.parts[p];
                part.skin.clear(); // skin attributes without a skin: draw rigid
                out.nodes.push_back({p, global[n]});
            }
        }
    }
    if (scene >= a.scenes.size())
        for (uint32_t p = 0; p < out.parts.size(); ++p) out.nodes.push_back({p, float4x4{}});
    // Drop parts no node draws (meshes copied for skinning above).
    std::vector<int> keep(out.parts.size(), -1);
    std::vector<PartData> used;
    for (auto& nd : out.nodes) {
        if (keep[nd.part] < 0) {
            keep[nd.part] = (int)used.size();
            used.push_back(std::move(out.parts[nd.part]));
        }
        nd.part = (uint32_t)keep[nd.part];
    }
    out.parts = std::move(used);
    if (out.parts.empty()) {
        error = "file contains no triangle meshes";
        return false;
    }
    return true;
}

} // namespace kairn
