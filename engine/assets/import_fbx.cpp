// FBX (.fbx, binary and ASCII) and Wavefront .obj import via ufbx.
#include "assets/model.h"

#include <meshoptimizer.h>
#include <ufbx.h>

#include <unordered_map>

namespace fs = std::filesystem;

namespace kairn {
namespace {

std::string str(ufbx_string s) { return std::string(s.data, s.length); }

// Locate a texture referenced by an FBX: embedded bytes, or a file next to the FBX, or the recorded path.
uint32_t addTexture(const ufbx_texture* t, const fs::path& dir, bool srgb, ModelData& out,
                    std::unordered_map<const ufbx_texture*, uint32_t>& cache) {
    if (!t) return kNoImage;
    if (auto it = cache.find(t); it != cache.end()) {
        if (srgb) out.images[it->second].srgb = true;
        return it->second;
    }
    ImageSource src;
    src.srgb = srgb;
    if (t->content.size > 0) {
        src.bytes.assign((const uint8_t*)t->content.data, (const uint8_t*)t->content.data + t->content.size);
    } else {
        std::error_code ec;
        fs::path candidates[] = {dir / str(t->relative_filename), fs::path(str(t->absolute_filename)),
                                 dir / fs::path(str(t->filename)).filename()};
        for (auto& c : candidates) {
            if (!c.empty() && fs::is_regular_file(c, ec)) {
                src.file = c;
                break;
            }
        }
        if (src.file.empty()) {
            out.warnings.push_back("texture not found: " + str(t->filename));
            return kNoImage;
        }
    }
    uint32_t idx = (uint32_t)out.images.size();
    out.images.push_back(std::move(src));
    cache[t] = idx;
    return idx;
}

} // namespace

bool importFbx(const fs::path& file, ModelData& out, std::string& error) {
    ufbx_load_opts opts = {};
    opts.target_axes = ufbx_axes_right_handed_y_up;
    opts.target_unit_meters = 1.0f;
    opts.generate_missing_normals = true;
    ufbx_error uerr;
    // ufbx takes a UTF-8 path on every platform (fs::path is UTF-16 on Windows).
    std::u8string path8 = file.u8string();
    ufbx_scene* scene = ufbx_load_file((const char*)path8.c_str(), &opts, &uerr);
    if (!scene) {
        char buf[1024];
        ufbx_format_error(buf, sizeof buf, &uerr);
        error = buf;
        return false;
    }

    std::unordered_map<const ufbx_material*, uint32_t> matIndex;
    std::unordered_map<const ufbx_texture*, uint32_t> texCache;
    fs::path dir = file.parent_path();
    for (size_t i = 0; i < scene->materials.count; ++i) {
        const ufbx_material* m = scene->materials.data[i];
        MaterialData md;
        ufbx_vec4 bc = m->pbr.base_color.value_vec4;
        float factor = m->pbr.base_factor.has_value ? (float)m->pbr.base_factor.value_real : 1.f;
        float opacity = m->pbr.opacity.has_value ? (float)m->pbr.opacity.value_real : 1.f;
        md.baseColor = {(float)bc.x * factor, (float)bc.y * factor, (float)bc.z * factor, opacity};
        md.metallic = m->pbr.metalness.has_value ? (float)m->pbr.metalness.value_real : 0.f;
        md.roughness = m->pbr.roughness.has_value ? (float)m->pbr.roughness.value_real : 0.6f;
        ufbx_vec4 ec = m->pbr.emission_color.value_vec4;
        float ef = m->pbr.emission_factor.has_value ? (float)m->pbr.emission_factor.value_real : 1.f;
        md.emissive = float3{(float)ec.x, (float)ec.y, (float)ec.z} * ef;
        md.baseColorImage = addTexture(m->pbr.base_color.texture, dir, true, out, texCache);
        md.normalImage = addTexture(m->pbr.normal_map.texture, dir, false, out, texCache);
        md.emissiveImage = addTexture(m->pbr.emission_color.texture, dir, true, out, texCache);
        md.occlusionImage = addTexture(m->pbr.ambient_occlusion.texture, dir, false, out, texCache);
        // FBX stores roughness/metalness as separate single-channel maps; packed support comes with the cooker.
        matIndex[m] = (uint32_t)out.materials.size();
        out.materials.push_back(md);
    }
    uint32_t defaultMaterial = (uint32_t)out.materials.size();
    out.materials.push_back(MaterialData{.metallic = 0, .roughness = 0.6f});

    std::vector<uint32_t> tri;
    for (size_t ni = 0; ni < scene->nodes.count; ++ni) {
        const ufbx_node* node = scene->nodes.data[ni];
        const ufbx_mesh* mesh = node->mesh;
        if (!mesh) continue;
        float4x4 local;
        for (int c = 0; c < 4; ++c) {
            local.m[c][0] = (float)node->geometry_to_world.cols[c].x;
            local.m[c][1] = (float)node->geometry_to_world.cols[c].y;
            local.m[c][2] = (float)node->geometry_to_world.cols[c].z;
        }
        tri.resize(mesh->max_face_triangles * 3);
        for (size_t pi = 0; pi < mesh->material_parts.count; ++pi) {
            const ufbx_mesh_part& mp = mesh->material_parts.data[pi];
            if (mp.num_triangles == 0) continue;
            std::vector<Vertex> corners;
            corners.reserve(mp.num_triangles * 3);
            for (size_t f = 0; f < mp.face_indices.count; ++f) {
                ufbx_face face = mesh->faces.data[mp.face_indices.data[f]];
                uint32_t n = ufbx_triangulate_face(tri.data(), tri.size(), mesh, face);
                for (uint32_t k = 0; k < n * 3; ++k) {
                    uint32_t ix = tri[k];
                    Vertex v{};
                    ufbx_vec3 p = ufbx_get_vertex_vec3(&mesh->vertex_position, ix);
                    ufbx_vec3 nrm = ufbx_get_vertex_vec3(&mesh->vertex_normal, ix);
                    v.pos[0] = (float)p.x; v.pos[1] = (float)p.y; v.pos[2] = (float)p.z;
                    v.normal[0] = (float)nrm.x; v.normal[1] = (float)nrm.y; v.normal[2] = (float)nrm.z;
                    if (mesh->vertex_uv.exists) {
                        ufbx_vec2 uv = ufbx_get_vertex_vec2(&mesh->vertex_uv, ix);
                        v.uv[0] = (float)uv.x;
                        v.uv[1] = 1.f - (float)uv.y; // FBX UV origin is bottom-left
                    }
                    corners.push_back(v);
                }
            }
            // Weld identical corners into an indexed mesh.
            PartData part;
            std::vector<uint32_t> remap(corners.size());
            size_t unique = meshopt_generateVertexRemap(remap.data(), nullptr, corners.size(), corners.data(),
                                                        corners.size(), sizeof(Vertex));
            part.vertices.resize(unique);
            meshopt_remapVertexBuffer(part.vertices.data(), corners.data(), corners.size(), sizeof(Vertex), remap.data());
            part.indices.resize(corners.size());
            meshopt_remapIndexBuffer(part.indices.data(), nullptr, corners.size(), remap.data());

            const ufbx_material* mat = mp.index < mesh->materials.count ? mesh->materials.data[mp.index] : nullptr;
            part.material = mat && matIndex.count(mat) ? matIndex[mat] : defaultMaterial;
            out.nodes.push_back({(uint32_t)out.parts.size(), local});
            out.parts.push_back(std::move(part));
        }
    }
    ufbx_free_scene(scene);
    if (out.parts.empty()) {
        error = "file contains no meshes";
        return false;
    }
    return true;
}

} // namespace kairn
