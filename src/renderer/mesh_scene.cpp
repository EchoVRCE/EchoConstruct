#include <echo/renderer/mesh_scene.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/probe_scene.hpp>

namespace echo::render {
namespace {

// The backdrop's identity instance belongs to no class and no placement.
constexpr u32 kNoClass = 0xFFFFFFFFu;

std::string hex_asset(u64 v) {
    char buffer[19];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(v));
    return std::string(buffer);
}

// One submesh of one decoded asset: an index range into the shared buffers.
struct SubmeshRange {
    u32 index_count{};
    u32 first_index{};
    i32 base_vertex{};
    u32 material_index{};
    u64 material{};
    u8  uv_set{};
    u32 shaderset_index{MeshBatch::kNoShaderSet};
    u64 own_shaderset{};
    u32 own_element{};
    u32 mesh_row{MeshBatch::kNoMeshRow};
    u32 row_vertices{};
    u32 row_triangle_base{};
    Aabb row_bounds{};
};

// A decoded asset's submesh ranges, plus the tier accounting the over-draw claim rests on.
struct DecodedAsset {
    std::vector<SubmeshRange> submeshes;
    u32                       rows_near{};
    u32                       rows_total{};
    u64                       root_model{};
};

// The format always carries NORMAL, but a mesh that somehow lacks one still has to shade: the
// normals are then DERIVED from the triangles rather than defaulted to a constant, because a
// constant normal is a fabricated shading input in the one pass that must not have any.
void derive_normals(std::vector<MeshVertexPNT>& vertices, std::size_t first,
                    const std::vector<u32>& indices, std::size_t index_first) {
    for (std::size_t i = index_first; i + 2 < indices.size(); i += 3) {
        MeshVertexPNT& a = vertices[first + indices[i]];
        MeshVertexPNT& b = vertices[first + indices[i + 1]];
        MeshVertexPNT& c = vertices[first + indices[i + 2]];
        const f32     u[3] = {b.pos[0] - a.pos[0], b.pos[1] - a.pos[1], b.pos[2] - a.pos[2]};
        const f32     v[3] = {c.pos[0] - a.pos[0], c.pos[1] - a.pos[1], c.pos[2] - a.pos[2]};
        const f32     n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
                              u[0] * v[1] - u[1] * v[0]};
        for (MeshVertexPNT* vert : {&a, &b, &c}) {
            for (int k = 0; k < 3; ++k) vert->normal[k] += n[k];
        }
    }
    for (std::size_t i = first; i < vertices.size(); ++i) {
        f32*      n = vertices[i].normal;
        const f32 len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 0.f) {
            for (int k = 0; k < 3; ++k) n[k] /= len;
        }
    }
}

// Every index of a row lands inside that row's own vertex buffer. A row that fails this would have
// the GPU fetch a vertex the resource does not contain.
bool indices_fit(const std::vector<u32>& indices, std::size_t vertex_count) noexcept {
    for (u32 index : indices) {
        if (static_cast<std::size_t>(index) >= vertex_count) return false;
    }
    return true;
}

// Where one decoded mesh row landed in the shared buffers.
struct RowUpload {
    bool        ok{};
    std::size_t vertex_base{};
    std::size_t index_base{};
};

// ECHO_UV1_AS_UV0 (material_law_tests' uv1 A/B, a must-fail lever): set, every row takes the TEXCOORD0
// fallback for TEXCOORD1, so the UV1.zw readers sample at uv.
bool uv1_as_uv0() {
    static const bool value = [] {
        char*       env = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&env, &size, "ECHO_UV1_AS_UV0") != 0 || env == nullptr) return false;
        std::free(env);
        return true;
    }();
    return value;
}

// Appends one row's vertices and indices to the scene's shared buffers. Both resource kinds go
// through this, so neither can drift from the other on normal handling or on base offsets.
// `uv1` is the row's TEXCOORD1; a row that declares none takes TEXCOORD0, the bytes TEXCOORD1 aliases
// under the stock modal layout (mesh_encoder.cpp's census).
RowUpload upload_row(MeshScene& out, const std::vector<float>& positions,
                     const std::vector<float>& normals, const std::vector<float>& uv,
                     const std::vector<u32>& colours, const std::vector<u32>& indices,
                     bool flip_v, const std::vector<float>& tangents, const std::vector<u32>& colours1,
                     const std::vector<float>& uv1) {
    const std::vector<float>& second_uv = uv1.empty() || uv1_as_uv0() ? uv : uv1;
    if (positions.empty() || indices.empty()) return {};
    RowUpload where;
    where.vertex_base = out.vertices.size();
    where.index_base = out.indices.size();
    const std::size_t vertex_count = positions.size() / 3;
    out.vertices.resize(where.vertex_base + vertex_count);
    for (std::size_t v = 0; v < vertex_count; ++v) {
        MeshVertexPNT& dst = out.vertices[where.vertex_base + v];
        for (int k = 0; k < 3; ++k) dst.pos[k] = positions[v * 3 + static_cast<std::size_t>(k)];
        if (normals.size() >= (v + 1) * 3) {
            for (int k = 0; k < 3; ++k) {
                dst.normal[k] = normals[v * 3 + static_cast<std::size_t>(k)];
            }
        }
        if (uv.size() >= (v + 1) * 2) {
            dst.uv[0] = uv[v * 2];
            dst.uv[1] = flip_v ? 1.f - uv[v * 2 + 1] : uv[v * 2 + 1];
        }
        if (second_uv.size() >= (v + 1) * 2) {
            dst.uv1[0] = second_uv[v * 2];
            dst.uv1[1] = flip_v ? 1.f - second_uv[v * 2 + 1] : second_uv[v * 2 + 1];
        }
        if (v < colours.size()) dst.colour = colours[v];
        if (tangents.size() >= (v + 1) * 4) {
            for (int k = 0; k < 4; ++k) dst.tangent[k] = tangents[v * 4 + static_cast<std::size_t>(k)];
        }
        if (v < colours1.size()) dst.colour1 = colours1[v];
    }
    out.indices.insert(out.indices.end(), indices.begin(), indices.end());
    if (normals.size() < vertex_count * 3) {
        derive_normals(out.vertices, where.vertex_base, out.indices, where.index_base);
    }
    where.ok = true;
    return where;
}

// Overwrites the texture coordinates of the vertices ONE DRAW owns. The caller must have checked
// that the draw's indices stay inside that span, or this writes over a neighbouring draw's set.
void write_uv_span(std::vector<MeshVertexPNT>& vertices, std::size_t vertex_base,
                   const std::vector<float>& uv, u32 first_vertex, u32 vertex_count, bool flip_v) {
    for (u32 v = 0; v < vertex_count; ++v) {
        const std::size_t at = vertex_base + first_vertex + v;
        const std::size_t src = (static_cast<std::size_t>(first_vertex) + v) * 2;
        if (at >= vertices.size() || src + 1 >= uv.size()) return;
        vertices[at].uv[0] = uv[src];
        vertices[at].uv[1] = flip_v ? 1.f - uv[src + 1] : uv[src + 1];
    }
}

// Every index of this draw addresses a vertex the draw itself owns. When it does not, the draw
// shares vertices with its neighbours and may not rewrite their UV set.
bool indices_inside_span(const std::vector<u32>& indices, u32 first_index, u32 index_count,
                         u32 first_vertex, u32 vertex_count) noexcept {
    const std::size_t end = static_cast<std::size_t>(first_index) + index_count;
    if (end > indices.size()) return false;
    const u64 lo = first_vertex;
    const u64 hi = static_cast<u64>(first_vertex) + vertex_count;
    for (std::size_t i = first_index; i < end; ++i) {
        if (indices[i] < lo || indices[i] >= hi) return false;
    }
    return true;
}

// The base colour's UV set, as the material names it. Absent material, absent property and absent
// catalogue all mean set 0 -- which is what 507 of the 508 textured world materials ask for.
u8 uv_set_for(MaterialCatalogue* materials, u64 material_name) {
    if (materials == nullptr || material_name == 0) return 0;
    return materials->lookup(static_cast<Symbol64>(material_name)).base_uv_set;
}

// The placements of one scene class kind, grouped by the asset they reference. Decode order is the
// asset key, not hash-map order: a scene built twice must produce the same buffers.
std::vector<u64> assets_by_key(const SceneData& scene, ClassKind kind,
                               std::unordered_map<u64, std::vector<const GpuInstance*>>& by_asset) {
    for (const GpuInstance& inst : scene.instances) {
        if (inst.klass >= scene.classes.size()) continue;
        const SceneClass& klass = scene.classes[inst.klass];
        if (klass.kind != kind) continue;
        by_asset[klass.key].push_back(&inst);
    }
    std::vector<u64> assets;
    assets.reserve(by_asset.size());
    for (const auto& entry : by_asset) assets.push_back(entry.first);
    std::sort(assets.begin(), assets.end());
    return assets;
}

// -- The CGMeshListResource (per-actor / dynamic) pass -------------------------------------------
//
// ★★ NO `rows_for_distance` APPEARS HERE AND NONE MAY BE ADDED. The sibling resource has LOD
//    tiers; this one does not, measured over the whole bucket: no LOD table, `lodchildindices`
//    empty on 626/626 files, `lod_near`/`lod_far` == 1e6 on 3,762/3,762 meshes
//    (recon/meshlist_layouts §9.5). Every mesh row of a dynamic asset is drawn. LOD for these
//    meshes is selected by the ACTOR's components (CModelLODCR / CActorLODCR / CComponentLODCR),
//    which are not decoded -- a published gap, not a number invented here.
void build_dynamic_meshes(const SceneData& scene, MeshProvider& provider, bool flip_v,
                          MeshScene& out) {
    const bool draw_unposed = out.draw_unposed_skinned;
    const bool draw_hidden = out.draw_hidden_at_rest;
    std::unordered_map<u64, std::vector<const GpuInstance*>> by_asset;
    const std::vector<u64> assets = assets_by_key(scene, ClassKind::DynamicMeshAsset, by_asset);
    out.dyn_assets_requested = static_cast<u32>(assets.size());

    MeshBlobs blobs;
    for (u64 asset : assets) {
        blobs.header.clear();
        blobs.gpu.clear();
        blobs.scene.clear();
        if (!provider.fetch(static_cast<Symbol64>(asset), blobs)) {
            ++out.dyn_assets_missing;
            continue;
        }
        codecs::MeshListReader reader;
        std::string            error;
        if (!reader.decode(blobs.header, blobs.gpu, error)) {
            ++out.dyn_assets_failed;
            out.diagnostics.push_back({Severity::Warning, "RND.MESHLIST.DECODE",
                                       "dynamic mesh " + hex_asset(asset) + " did not decode: "
                                           + error,
                                       hex_asset(asset), std::nullopt});
            continue;
        }
        ++out.dyn_assets_decoded;

        const codecs::MeshListResource& res = reader.resource();
        // The 56-byte all-zero stub is VALID and means "no geometry" -- 61 of the 626 stock files
        // are exactly that, so it is counted rather than warned about.
        if (res.meshes.empty()) {
            ++out.dyn_assets_empty;
            continue;
        }

        // Each draw's material is the model scene's +2832[ +2888[renderparams +44].+20 ], and the same
        // +2888 row names its shaderset and variant.
        codecs::SceneResource model_scene;
        if (!blobs.scene.empty()) {
            if (Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(blobs.scene); decoded.ok()) {
                model_scene = std::move(decoded.value());
            }
        }

        std::vector<const GpuInstance*> placements = by_asset[asset];
        std::stable_sort(placements.begin(), placements.end(), [&](const GpuInstance* a, const GpuInstance* b) {
            return rest_draw(a->flags, draw_unposed, draw_hidden) < rest_draw(b->flags, draw_unposed, draw_hidden);
        });
        u32 posed_count = 0;
        u32 visible_count = 0;
        for (const GpuInstance* inst : placements) {
            const RestDraw rest = rest_draw(inst->flags, draw_unposed, draw_hidden);
            posed_count += rest == RestDraw::AllRows ? 1u : 0u;
            visible_count += rest != RestDraw::None ? 1u : 0u;
        }
        out.dyn_hidden_at_rest += static_cast<u32>(placements.size()) - visible_count;
        const u32         first_instance = static_cast<u32>(out.instances.size());
        const std::size_t batches_before = out.batches.size();

        for (u32 row = 0; row < res.meshes.size(); ++row) {
            const codecs::MeshListRow& row_mesh = res.meshes[row];
            const bool skinned = row_mesh.vertex_buffer < res.vertex_buffers.size()
                                 && res.vertex_buffers[row_mesh.vertex_buffer].skinned();
            const u32  run = skinned ? posed_count : visible_count;
            if (skinned) out.dyn_unposed_skinned_hidden += visible_count - posed_count;
            const std::vector<float> positions = reader.positions(row);
            const std::vector<float> normals = reader.normals(row);
            const std::vector<float> uv = reader.texcoords(row, 0);
            const std::vector<u32>   indices = reader.indices(row);
            // ★ THE FILE IS UNTRUSTED INPUT. An index past the row's vertex buffer is a vertex
            //   fetch outside the resource the GPU was handed, so the row is refused here rather
            //   than uploaded and drawn. Counted, so a corpus that starts producing them says so.
            if (!indices_fit(indices, positions.size() / 3)) {
                ++out.dyn_rows_bad_index;
                continue;
            }
            // TEXCOORD0: a material's UV-set property is not read for dynamic rows.
            if (uv.empty()) ++out.uv_rows_without_set;
            const RowUpload where = upload_row(out, positions, normals, uv, reader.colours(row, 0), indices, flip_v,
                                               reader.tangents(row), reader.colours(row, 1), reader.texcoords(row, 1));
            if (!where.ok) continue;
            ++out.dyn_rows;

            const codecs::MeshListRow& mesh = res.meshes[row];
            if (skinned) {
                // Drawn in BIND POSE. Skinning needs a bone cache this resource does not carry
                // (recon/meshlist_layouts §9.4); the count is published so the gap is visible.
                ++out.dyn_rows_skinned;
            }

            // Every renderparams row of this mesh, for what the repeated material passes WOULD
            // have submitted. Measured, not assumed, so the 1.93x claim has a per-level number.
            for (u32 d = 0; d < mesh.draw_count; ++d) {
                const u32 at = mesh.draw_first + d;
                if (at >= res.draws.size()) continue;
                out.dyn_triangles_all_passes += res.draws[at].index_count / 3;
            }

            for (u32 at : res.distinct_draws(row)) {
                if (at >= res.draws.size()) continue;
                const codecs::MeshListDraw& draw = res.draws[at];
                if (draw.index_count == 0) continue;
                // 4 == TRIANGLE LIST on 5,632/5,632 stock rows. Anything else means the index
                // stream is not triangles, and rasterising it as triangles is confident garbage.
                if (draw.prim_type != 4) {
                    ++out.dyn_draws_skipped;
                    continue;
                }
                if (static_cast<std::size_t>(draw.first_index) + draw.index_count > indices.size()) {
                    ++out.dyn_draws_out_of_range;
                    continue;
                }
                MeshBatch batch;
                batch.index_count = draw.index_count;
                batch.first_index = static_cast<u32>(where.index_base) + draw.first_index;
                // ★★ THE INDICES ARE ABSOLUTE WITHIN THE ROW'S VERTEX BUFFER, SO `first_vertex` IS
                //    NOT ADDED HERE -- AND THAT IS A MEASUREMENT THAT OVERTURNED THE WRITTEN
                //    CONTRACT. recon/meshlist_layouts §8 sketches the engine's call as
                //    `DrawIndexed(index_count, first_index, first_vertex)`, which would put
                //    `first_vertex` in BaseVertexLocation and make the stored indices relative to
                //    it. `tests/preview_main.cpp` section I.c takes every draw whose
                //    `first_vertex` is non-zero -- the only ones that can tell the readings apart
                //    -- and asks which reading keeps the span inside the vertex buffer: 3 of 3 on
                //    mpl_arena_a and 79 of 79 on mpl_combat_dyson are ABSOLUTE-ONLY, and none is
                //    relative-consistent. Adding `first_vertex` would have fetched vertices past
                //    the end of the row, which draws the right object out of the wrong triangles.
                batch.base_vertex = static_cast<i32>(where.vertex_base);
                batch.material_index = draw.material_index;
                batch.material = 0;
                if (draw.shaderset_index < model_scene.table_2888.size()) {
                    const u8* record = model_scene.table_2888[draw.shaderset_index].data();
                    u32 material_row = 0;
                    std::memcpy(&material_row, record + 20, 4);
                    if (material_row < model_scene.symbols_2832.size()) {
                        batch.material = model_scene.symbols_2832[material_row];
                        std::memcpy(&batch.shaderset, record, 8);
                        std::memcpy(&batch.shaderset_index, record + 16, 4);
                    }
                }
                if (batch.material != 0) ++out.dyn_draws_material;
                else ++out.dyn_draws_materialless;
                batch.uv_set = 0;
                batch.first_instance = first_instance;
                batch.instance_count = run;
                batch.run_count = static_cast<u32>(placements.size());
                batch.skinned = skinned;
                batch.row_bounds = {{mesh.aabb_min[0], mesh.aabb_min[1], mesh.aabb_min[2]}, {mesh.aabb_max[0], mesh.aabb_max[1], mesh.aabb_max[2]}};
                out.batches.push_back(batch);
                out.dyn_triangles += draw.index_count / 3;
                out.dyn_triangles_drawn += static_cast<u64>(draw.index_count / 3) * run;
            }
        }

        // Rows that decoded but produced no drawable range leave the instance run unwritten, so
        // `first_instance` stays meaningful for the assets that follow.
        if (out.batches.size() == batches_before) continue;
        for (const GpuInstance* inst : placements) out.instances.push_back(*inst);
        out.drawn_dynamic_assets.push_back(asset);
        out.dyn_placements_drawn += static_cast<u32>(placements.size());
    }
}

}  // namespace

static void append_environment(EnvironmentProvider& provider, MaterialCatalogue* materials, bool flip_v, MeshScene& out);

namespace {

// ★ THE EXTENT OF WHAT IS ACTUALLY DRAWN, walked from the geometry rather than approximated from
//   the placements. Each batch's local AABB comes from its OWN index range — a batch is a slice of
//   a shared vertex buffer, so taking the whole buffer's extent would give every batch of a mesh
//   the whole mesh's box — and each of its instances contributes 8 transformed corners, which is
//   exact for an affine placement.
void measure_world_bounds(MeshScene& out) {
    out.has_bounds = false;
    out.bounds.lo = Vec3{+1e30f, +1e30f, +1e30f};
    out.bounds.hi = Vec3{-1e30f, -1e30f, -1e30f};

    for (const MeshBatch& batch : out.batches) {
        // The backdrop's r = 478 shell would make every framing the whole sky.
        if (batch.instance_count == 0 || batch.index_count == 0 || batch.environment) continue;

        Vec3 lo{+1e30f, +1e30f, +1e30f};
        Vec3 hi{-1e30f, -1e30f, -1e30f};
        bool any = false;
        for (u32 i = 0; i < batch.index_count; ++i) {
            const std::size_t at = static_cast<std::size_t>(batch.first_index) + i;
            if (at >= out.indices.size()) break;
            const std::int64_t v =
                static_cast<std::int64_t>(out.indices[at]) + batch.base_vertex;
            if (v < 0 || static_cast<std::size_t>(v) >= out.vertices.size()) continue;
            const MeshVertexPNT& vert = out.vertices[static_cast<std::size_t>(v)];
            lo.x = std::min(lo.x, vert.pos[0]);
            lo.y = std::min(lo.y, vert.pos[1]);
            lo.z = std::min(lo.z, vert.pos[2]);
            hi.x = std::max(hi.x, vert.pos[0]);
            hi.y = std::max(hi.y, vert.pos[1]);
            hi.z = std::max(hi.z, vert.pos[2]);
            any = true;
        }
        if (!any) continue;

        const f32 corners[8][3] = {{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {lo.x, hi.y, lo.z},
                                   {hi.x, hi.y, lo.z}, {lo.x, lo.y, hi.z}, {hi.x, lo.y, hi.z},
                                   {lo.x, hi.y, hi.z}, {hi.x, hi.y, hi.z}};
        for (u32 n = 0; n < batch.instance_count; ++n) {
            const std::size_t index = static_cast<std::size_t>(batch.first_instance) + n;
            if (index >= out.instances.size()) break;
            const f32* w = out.instances[index].world;   // row-major 3x4; column 3 is translation
            for (const auto& c : corners) {
                const f32 x = w[0] * c[0] + w[1] * c[1] + w[2] * c[2] + w[3];
                const f32 y = w[4] * c[0] + w[5] * c[1] + w[6] * c[2] + w[7];
                const f32 z = w[8] * c[0] + w[9] * c[1] + w[10] * c[2] + w[11];
                out.bounds.lo.x = std::min(out.bounds.lo.x, x);
                out.bounds.lo.y = std::min(out.bounds.lo.y, y);
                out.bounds.lo.z = std::min(out.bounds.lo.z, z);
                out.bounds.hi.x = std::max(out.bounds.hi.x, x);
                out.bounds.hi.y = std::max(out.bounds.hi.y, y);
                out.bounds.hi.z = std::max(out.bounds.hi.z, z);
                out.has_bounds = true;
            }
        }
    }
    if (!out.has_bounds) out.bounds = Aabb{};
}

}  // namespace

MeshScene build_mesh_scene(const SceneData& scene, const MeshSources& sources) {
    const auto started = std::chrono::steady_clock::now();
    MeshScene  out;

    // Placements grouped by the mesh they reference, so every instance of one asset is contiguous
    // and a submesh becomes ONE instanced draw rather than one draw per placement.
    std::unordered_map<u64, std::vector<const GpuInstance*>> by_asset;
    const std::vector<u64> assets =
        sources.statics != nullptr
            ? assets_by_key(scene, ClassKind::MeshAsset, by_asset)
            : std::vector<u64>{};
    out.assets_requested = static_cast<u32>(by_asset.size());

    std::unordered_map<u64, DecodedAsset> decoded;
    MeshBlobs                             blobs;
    for (u64 asset : assets) {
        blobs.header.clear();
        blobs.gpu.clear();
        blobs.root_model = 0;
        if (!sources.statics->fetch(static_cast<Symbol64>(asset), blobs)) {
            ++out.assets_missing;
            continue;
        }
        codecs::MeshResourceReader reader;
        std::string                error;
        if (!reader.decode(blobs.header, blobs.gpu, error)) {
            ++out.assets_failed;
            out.diagnostics.push_back({Severity::Warning, "RND.MESH.DECODE",
                                       "mesh asset " + hex_asset(asset) + " did not decode: " + error,
                                       hex_asset(asset), std::nullopt});
            continue;
        }
        ++out.assets_decoded;

        const codecs::MeshResource& res = reader.resource();
        DecodedAsset                entry;
        entry.rows_total = static_cast<u32>(res.meshes.size());
        entry.root_model = blobs.root_model;
        // A header the engine's model load refuses binds no rows of its own.
        const Result<codecs::ModelLoadFacts> load_facts = codecs::model_load_facts(blobs.header);
        const std::vector<std::pair<u64, u32>> no_rows;
        const std::vector<std::pair<u64, u32>>& own_rows = load_facts.ok() ? load_facts.value().shaderset_rows : no_rows;

        // The near-field tier only. `rows_for_distance` owns the choice; nothing here reimplements
        // tier maths, because five stock files break the naive form.
        for (u32 row : res.rows_for_distance(0.0f)) {
            if (row >= res.meshes.size()) continue;
            ++entry.rows_near;

            const std::vector<float>         positions = reader.positions(row);
            const std::vector<float>         normals = reader.normals(row);
            const std::vector<float>         uv0 = reader.texcoords(row, 0);
            const std::vector<std::uint32_t> indices = reader.indices(row);
            // The applyvtxcolor emissive variants multiply by COLOR0 (ps_20:952-966): it is the
            // bright border mask on the arena's frame meshes.
            const std::vector<std::uint32_t> colours = reader.colours(row, 0);
            if (!indices_fit(indices, positions.size() / 3)) {
                ++out.rows_bad_index;
                continue;
            }
            if (uv0.empty()) ++out.uv_rows_without_set;
            const RowUpload where = upload_row(out, positions, normals, uv0, colours, indices, sources.flip_v,
                                               reader.tangents(row), reader.colours(row, 1), reader.texcoords(row, 1));
            if (!where.ok) continue;
            const std::size_t vertex_base = where.vertex_base;
            const std::size_t index_base = where.index_base;

            const codecs::MeshRow& mesh = res.meshes[row];
            for (u32 d = 0; d < mesh.draw_count; ++d) {
                const u32 draw_index = mesh.draw_first + d;
                if (draw_index >= res.draws.size()) continue;
                const codecs::MeshDraw& draw = res.draws[draw_index];
                if (draw.index_count == 0) continue;
                SubmeshRange range;
                range.index_count = draw.index_count;
                range.first_index = static_cast<u32>(index_base) + draw.first_index;
                range.base_vertex = static_cast<i32>(vertex_base);
                range.material_index = draw.material_index;
                range.material = draw.material_index < res.material_names.size()
                                     ? res.material_names[draw.material_index]
                                     : 0;
                // ★ CGRenderParams+44 addresses the LEVEL's table, not the model's. Slots +48..+60
                //   are the extra passes (prepass, depth-only, velocity) and index the same table;
                //   this preview has one opaque pass, so it carries slot 0 and nothing else.
                range.shaderset_index = draw.shaderset_index;
                if (draw.shaderset_index < own_rows.size()) {
                    range.own_shaderset = own_rows[draw.shaderset_index].first;
                    range.own_element = own_rows[draw.shaderset_index].second;
                }
                range.mesh_row = row;
                range.row_bounds = {{mesh.aabb_min[0], mesh.aabb_min[1], mesh.aabb_min[2]}, {mesh.aabb_max[0], mesh.aabb_max[1], mesh.aabb_max[2]}};
                range.row_triangle_base = draw.first_index / 3;
                range.row_vertices = static_cast<u32>(positions.size() / 3);
                range.uv_set = uv_set_for(sources.materials, range.material);
                if (range.uv_set != 0) {
                    ++out.uv_draws_non_zero_set;
                    // The draws of a row partition its vertex buffer, so a draw may rewrite the UV
                    // set of the vertices it owns -- but only after that is CHECKED on this draw,
                    // because a shared vertex would take its neighbour's coordinates with it.
                    if (indices_inside_span(indices, draw.first_index, draw.index_count,
                                            draw.first_vertex, draw.vertex_count)) {
                        write_uv_span(out.vertices, vertex_base,
                                      reader.texcoords(row, range.uv_set), draw.first_vertex,
                                      draw.vertex_count, sources.flip_v);
                    } else {
                        ++out.uv_draws_shared_range;
                        range.uv_set = 0;
                    }
                }
                entry.submeshes.push_back(range);
                out.triangles += draw.index_count / 3;
            }
        }
        decoded.emplace(asset, std::move(entry));
    }

    // Emit the instance runs and the batches that address them.
    for (u64 asset : assets) {
        const auto found = decoded.find(asset);
        if (found == decoded.end() || found->second.submeshes.empty()) continue;
        std::vector<const GpuInstance*>& placements = by_asset[asset];
        std::stable_sort(placements.begin(), placements.end(), [](const GpuInstance* a, const GpuInstance* b) {
            return (a->flags & kDrawSwitchFlags) < (b->flags & kDrawSwitchFlags);
        });
        out.drawn_assets.push_back(asset);
        out.placements_drawn += static_cast<u32>(placements.size());
        out.rows_near_tier += found->second.rows_near;
        out.rows_all_tiers += found->second.rows_total;

        for (auto run = placements.begin(); run != placements.end();) {
            const u32  switches = (*run)->flags & kDrawSwitchFlags;
            const auto run_end = std::find_if(run, placements.end(),
                                              [&](const GpuInstance* p) { return (p->flags & kDrawSwitchFlags) != switches; });
            const u32  first_instance = static_cast<u32>(out.instances.size());
            const u32  run_count = static_cast<u32>(run_end - run);
            for (; run != run_end; ++run) out.instances.push_back(**run);

            for (const SubmeshRange& range : found->second.submeshes) {
                MeshBatch batch;
                batch.index_count = range.index_count;
                batch.first_index = range.first_index;
                batch.base_vertex = range.base_vertex;
                batch.material_index = range.material_index;
                batch.material = range.material;
                batch.uv_set = range.uv_set;
                batch.model_asset = asset;
                batch.root_model = found->second.root_model;
                batch.shaderset_index = range.shaderset_index;
                batch.own_shaderset = range.own_shaderset;
                batch.own_element = range.own_element;
                batch.instance_model = (switches & kInstanceModelRow) != 0;
                batch.unscripted_instance_model = (switches & kUnscriptedInstanceModelRow) != 0;
                batch.canvas_receiver = (switches & kCanvasReceiverRow) != 0;
                batch.mesh_row = batch.instance_model || batch.unscripted_instance_model ? MeshBatch::kNoMeshRow : range.mesh_row;
                batch.row_vertices = range.row_vertices;
                batch.row_triangle_base = range.row_triangle_base;
                batch.row_bounds = range.row_bounds;
                batch.first_instance = first_instance;
                batch.instance_count = run_count;
                out.triangles_drawn += static_cast<u64>(range.index_count / 3) * run_count;
                out.batches.push_back(batch);
            }
        }
    }

    if (sources.dynamics != nullptr) {
        out.draw_unposed_skinned = sources.draw_unposed_skinned;
        out.draw_hidden_at_rest = sources.draw_hidden_at_rest;
        build_dynamic_meshes(scene, *sources.dynamics, sources.flip_v, out);
    }
    if (sources.environment != nullptr) append_environment(*sources.environment, sources.materials, sources.flip_v, out);

    // The silent-empty tripwire, at the point the failure would occur. A scene that references mesh
    // assets and produces no triangles is a defect, not an empty level -- the same law that caught
    // a nullptr-returning field accessor.
    if (out.assets_requested > 0 && out.triangles == 0) {
        out.diagnostics.push_back(
            {Severity::Blocking, "RND.MESH.EMPTY",
             "this level references " + std::to_string(out.assets_requested)
                 + " mesh assets and produced no triangles. The preview would draw markers over a "
                   "level that has geometry, which looks like a level with none.",
             "mesh-scene", std::nullopt});
    }
    // The same tripwire on the dynamic side, and it is separate on purpose: the static level can be
    // drawing perfectly while every per-actor mesh silently resolves to nothing, and one combined
    // counter would report that as a pass.
    if (out.dyn_assets_requested > 0
        && out.dyn_assets_decoded > out.dyn_assets_empty
        && out.dyn_triangles == 0) {
        out.diagnostics.push_back(
            {Severity::Blocking, "RND.MESHLIST.EMPTY",
             "this level references " + std::to_string(out.dyn_assets_requested)
                 + " dynamic mesh assets, " + std::to_string(out.dyn_assets_decoded)
                 + " of them decoded with geometry, and produced no triangles. Those actors would "
                   "draw as markers over meshes that are there.",
             "mesh-scene", std::nullopt});
    }

    measure_world_bounds(out);

    out.build_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return out;
}

static void append_environment(EnvironmentProvider& provider, MaterialCatalogue* materials, bool flip_v, MeshScene& out) {
    std::vector<u8> scene_bytes;
    MeshBlobs       blobs;
    if (!provider.fetch_scene(scene_bytes) || !provider.fetch_scene_meshes(blobs)) return;
    // A level with no meshes of its own ships a 56-byte all-zero header and an empty sidecar.
    if (blobs.gpu.empty()) return;
    const auto warn = [&](std::string text) {
        out.diagnostics.push_back({Severity::Warning, "RND.SCENEMESH.DECODE", std::move(text), "scene-mesh-list", std::nullopt});
    };
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(scene_bytes);
    if (!scene.ok()) {
        warn("the level's scene resource did not decode, so its backdrop is not drawn");
        return;
    }
    // The level's probes, for each row's k_probe_index; a level without a readable probe resource
    // leaves every row without one, as the renderer then has no cube to sample.
    std::vector<codecs::ProbePoint> probe_points;
    if (std::vector<u8> probe_bytes; provider.fetch_probe_resource(probe_bytes)) {
        if (Result<codecs::ReflectionProbeResource> probes = codecs::decode_probe_resource(probe_bytes); probes.ok())
            probe_points = probes.value().points;
    }
    Result<SceneMeshList> list = build_scene_mesh_list(blobs.header, blobs.gpu, scene.value().symbols_2832,
                                                      scene.value().table_2888, flip_v, probe_points);
    if (!list.ok()) {
        warn("the level's scene mesh list did not decode, so its backdrop is not drawn");
        return;
    }
    const MeshScene& env = list.value().mesh;
    const i32 vertex_base = static_cast<i32>(out.vertices.size());
    const u32 index_base = static_cast<u32>(out.indices.size());
    const u32 instance = static_cast<u32>(out.instances.size());
    const u32 env_light_base = static_cast<u32>(out.env_lighting.size());
    out.env_lighting.insert(out.env_lighting.end(), env.env_lighting.begin(), env.env_lighting.end());
    out.env_rows += env.env_rows;
    out.env_rows_paged += env.env_rows_paged;
    out.vertices.insert(out.vertices.end(), env.vertices.begin(), env.vertices.end());
    out.indices.insert(out.indices.end(), env.indices.begin(), env.indices.end());
    out.instances.push_back(env.instances.front());
    for (MeshBatch batch : env.batches) {
        // A material of class -1 (the arena's horizon rings and far panels, rows 2-6) holds no law: its
        // shaderset element's PS and texture defaults are the whole look. A PS the preview has not ported
        // is still drawn, through the generic law, so the geometry shows; it is counted and flagged so the
        // fallback census can name it.
        const codecs::MaterialResource* material =
            materials != nullptr ? materials->resource(static_cast<Symbol64>(batch.material)) : nullptr;
        if (material != nullptr && material->class_symbol == ~u64{0} && backdrop_shader(batch.shaderset) == nullptr
            && !lit_backdrop_shader(batch.shaderset)
            && (backdrop_program(batch.shaderset) == nullptr || !backdrop_program(batch.shaderset)->drawn)
            && shader_program(batch.shaderset, batch.shaderset_index) == nullptr) {
            batch.unported_backdrop = true;
            ++out.env_batches_unported;
        }
        batch.base_vertex += vertex_base;
        batch.first_index += index_base;
        batch.first_instance = instance;
        batch.mesh_row = MeshBatch::kNoMeshRow;   // no LIGHTUV: the scene's rows are not a model's
        batch.environment = true;
        if (batch.env_light != MeshBatch::kNoEnvLight) batch.env_light += env_light_base;
        out.batches.push_back(batch);
        ++out.env_batches;
        out.env_triangles += batch.index_count / 3;
    }
}

// The row's lighting record (MeshScene::env_lighting). The page and set are the row's own (+132, +136);
// the probe is the one nearest the row's bounding-sphere centre, the rule a placement without a stock
// probe byte gets, as the writer of reflectioncb.k_probe_index is not traced [I]; the light mask is +128
// and the directional-light byte 0xFF (every slot) [I].
static u32 append_env_lighting(const codecs::MeshListRow& row, const std::vector<float>& lightuv, u32 vertices,
                               std::span<const codecs::ProbePoint> probe_points, MeshScene& out) {
    const u32 at = static_cast<u32>(out.env_lighting.size());
    const u32 probe = probe_points.empty()
                          ? kEnvLightNone
                          : codecs::select_probe(probe_points, Vec3{row.sphere[0], row.sphere[1], row.sphere[2]});
    const bool paged = row.lightmap_page != kEnvLightNone && row.lightmap_set != kEnvLightNone
                       && lightuv.size() == static_cast<std::size_t>(vertices) * 2;
    const u32 lpidx = (probe & 0xFFu) | (0xFFu << 8) | ((row.scene_set_mask & 0xFFFFu) << 16);
    out.env_lighting.insert(out.env_lighting.end(), {lpidx, probe, paged ? row.lightmap_set : kEnvLightNone,
                                                     paged ? row.lightmap_page : kEnvLightNone});
    if (paged) {
        for (const float c : lightuv) out.env_lighting.push_back(std::bit_cast<u32>(c));
        ++out.env_rows_paged;
    }
    ++out.env_rows;
    return at;
}

Result<SceneMeshList> build_scene_mesh_list(const std::vector<u8>& header, const std::vector<u8>& gpu,
                                            std::span<const u64> materials,
                                            std::span<const std::array<u8, 24>> shadersets, bool flip_v,
                                            std::span<const codecs::ProbePoint> probe_points) {
    codecs::MeshListReader reader;
    std::string            error;
    if (!reader.decode(header, gpu, error)) {
        return std::vector{Diagnostic{Severity::Blocking, "RND.SCENEMESH.DECODE",
                                      "the level's scene mesh list did not decode: " + error, "", std::nullopt}};
    }
    const codecs::MeshListResource& res = reader.resource();
    SceneMeshList out;
    out.meshes = static_cast<u32>(res.meshes.size());
    for (u32 row = 0; row < res.meshes.size(); ++row) {
        const std::vector<float> positions = reader.positions(row);
        const std::vector<u32>   indices = reader.indices(row);
        if (!indices_fit(indices, positions.size() / 3)) {
            ++out.mesh.dyn_rows_bad_index;
            continue;
        }
        // Rows 7 and 8 carry their colour in COLOR0, which the applyvtxcolor variants multiply by.
        const RowUpload where = upload_row(out.mesh, positions, reader.normals(row), reader.texcoords(row, 0),
                                           reader.colours(row, 0), indices, flip_v, reader.tangents(row),
                                           reader.colours(row, 1), reader.texcoords(row, 1));
        if (!where.ok) continue;
        const u32 env_light = append_env_lighting(res.meshes[row], reader.texcoords(row, 4),
                                                  static_cast<u32>(positions.size() / 3), probe_points, out.mesh);
        for (u32 at : res.distinct_draws(row)) {
            const codecs::MeshListDraw& draw = res.draws[at];
            if (draw.index_count == 0) continue;
            if (draw.prim_type != 4
                || static_cast<std::size_t>(draw.first_index) + draw.index_count > indices.size()) {
                ++out.draws_skipped;
                continue;
            }
            if (draw.material_index >= materials.size()) {
                ++out.draws_bad_material;
                continue;
            }
            SceneShaderBinding binding;
            if (draw.shaderset_index < shadersets.size()) {
                const u8* record = shadersets[draw.shaderset_index].data();
                std::memcpy(&binding.shaderset, record, 8);
                std::memcpy(&binding.material, record + 8, 8);
                std::memcpy(&binding.variant, record + 16, 4);
                std::memcpy(&binding.material_index, record + 20, 4);
            } else {
                ++out.draws_bad_shaderset;
            }
            MeshBatch batch;
            batch.index_count = draw.index_count;
            batch.first_index = static_cast<u32>(where.index_base) + draw.first_index;
            batch.base_vertex = static_cast<i32>(where.vertex_base);   // absolute indices, as the dynamic pass
            batch.material_index = draw.material_index;
            batch.material = materials[draw.material_index];
            batch.mesh_row = row;
            batch.backdrop_row = row;
            batch.row_triangle_base = draw.first_index / 3;
            batch.first_instance = 0;
            batch.instance_count = 1;
            batch.shaderset = binding.shaderset;
            batch.shaderset_index = binding.variant;
            batch.sort_priority = draw.sort_priority;
            batch.env_light = env_light;
            out.mesh.batches.push_back(batch);
            out.batch_binding.push_back(binding);
            out.mesh.dyn_triangles += draw.index_count / 3;
        }
    }
    GpuInstance identity;
    identity.world[0] = identity.world[5] = identity.world[10] = 1.f;
    identity.rgba = 0xFFFFFFFFu;
    identity.flags = kInstanceVisible;
    identity.klass = kNoClass;
    identity.pad = kNoClass;
    out.mesh.instances.push_back(identity);
    measure_world_bounds(out.mesh);
    return out;
}

MeshScene make_ball_sphere(f32 radius, u32 rings, u32 segments) {
    rings = std::max(rings, 2u);
    segments = std::max(segments, 3u);
    MeshScene sphere;
    sphere.vertices.reserve(static_cast<std::size_t>(rings + 1) * (segments + 1));
    constexpr f32 kPi = 3.14159265358979f;
    for (u32 r = 0; r <= rings; ++r) {
        const f32 theta = kPi * static_cast<f32>(r) / static_cast<f32>(rings);
        const f32 y = std::cos(theta), ring = std::sin(theta);
        for (u32 s = 0; s <= segments; ++s) {
            const f32 phi = 2.f * kPi * static_cast<f32>(s) / static_cast<f32>(segments);
            const f32 x = ring * std::cos(phi), z = ring * std::sin(phi);
            MeshVertexPNT v;
            v.pos[0] = radius * x;
            v.pos[1] = radius * y;
            v.pos[2] = radius * z;
            v.normal[0] = x;
            v.normal[1] = y;
            v.normal[2] = z;
            v.uv[0] = static_cast<f32>(s) / static_cast<f32>(segments);
            v.uv[1] = static_cast<f32>(r) / static_cast<f32>(rings);
            v.tangent[0] = -std::sin(phi);
            v.tangent[2] = std::cos(phi);
            v.tangent[3] = 1.f;
            sphere.vertices.push_back(v);
        }
    }
    sphere.indices.reserve(static_cast<std::size_t>(rings) * segments * 6);
    for (u32 r = 0; r < rings; ++r) {
        for (u32 s = 0; s < segments; ++s) {
            const u32 a = r * (segments + 1) + s, b = a + segments + 1;
            sphere.indices.insert(sphere.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
    }
    return sphere;
}

}  // namespace echo::render
