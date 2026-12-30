// The GI pass on the DxrBaker (BAKE design 4.3.3, BK5b): the tables bake_transport.hlsli reads and
// the tile recorder for cs_gi_tile.

#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/rest_colour.hpp>
#include "dxr_internal.hpp"
#include "bake_watch.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "bake_gi_tile_cs.h"
#include "bake_gi_tag_cs.h"

namespace echo::render::bake {
namespace {

// Root parameter indices of GI_RS (bake_gi.hlsl).
enum GiRoot : UINT {
    kGiTile = 0, kGiTransport, kGiScene, kGiVertices, kGiIndices, kGiGeometries, kGiInstances, kGiTexels,
    kGiMaterials, kGiLights, kGiNodes, kGiEmitters, kGiDirectional, kGiTextureTable, kGiTextureTexels, kGiAccum,
    kGiEmissiveNodes, kGiEmissiveClusters, kGiEmissiveTris, kGiEmissiveLookup, kGiVertexColours, kGiPointSamples, kGiDirect,
    kGiLightRegions
};

constexpr u32 kGiPass = 1;   // TileConstants.pass: decorrelates the GI rotation from the visibility pass's

// bake_transport.hlsli's kTransport* and kMaterial* bits.
constexpr u32 kTransportAmbient = 1, kTransportEmissive = 2, kTransportDirectAtTexel = 4, kTransportEmissiveNee = 8,
              kTransportNeeDropped = 16, kTransportAmbientShortRange = 32, kTransportFireflyClamp = 64,
              kTransportNewHitNoLight = 128, kTransportNewHitEnds = 256, kTransportNewHitBlack = 512, kTransportNewHitNoNee = 1024, kTransportAfterNewNoLight = 2048,
              kTransportAfterNewNoHitEmission = 4096, kTransportAfterNewNoCrossed = 8192, kTransportAfterNewNoNee = 16384,
              kTransportWeighLights = 32768;
constexpr u64 kTagHeaderWords = u64{kSetSize} * kSetSize;   // bake_transport.hlsli kBakeTagHeader: the slot list
constexpr u32 kNoSlot = kNoTagSlot;
constexpr u32 kMaterialTwoSided = 4, kMaterialVertexColour = 8, kMaterialPassThrough = 16;
constexpr u32 kBakeLeafFlag = 0x80000000u;
constexpr f32 kInf = std::numeric_limits<f32>::infinity();


// ECHO_BAKE_TEXEL_LIGHTS: what a path vertex on an added placement reflects, per material range.
void log_new_instance_materials(const bakes::BakeInputs& in) {
    std::size_t n = 0;
    if (getenv_s(&n, nullptr, 0, "ECHO_BAKE_TEXEL_LIGHTS") != 0 || n == 0) return;
    for (const bakes::BakeInstance& inst : in.instances) {
        if ((inst.flags & bakes::kNewInstance) == 0) continue;
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count && r < in.refs.size(); ++r) {
            const bakes::BakeMesh& mesh = in.meshes[in.refs[r].mesh];
            for (const bakes::MaterialRange& range : mesh.ranges) {
                const bool has = range.material < in.materials.size();
                const bakes::BakeMaterial m = has ? in.materials[range.material] : bakes::BakeMaterial{};
                double mean[3] = {0, 0, 0};
                u32 w = 0, h = 0, srgb = 0;
                if (m.albedo_texture < in.textures.size()) {
                    const bakes::BakeTexture& t = in.textures[m.albedo_texture];
                    w = t.width, h = t.height, srgb = t.srgb ? 1u : 0u;
                    const std::size_t texels = t.rgba8.size() / 4;
                    for (std::size_t i = 0; i < texels; ++i)
                        for (int c = 0; c < 3; ++c) mean[c] += t.rgba8[i * 4 + c] / 255.0 / static_cast<double>(texels);
                }
                bake_log("NEW_MATERIAL instance %llx range material %u%s: albedo factor (%.3f %.3f %.3f) texture %u (%ux%u srgb %u, "
                         "mean8 %.3f %.3f %.3f) emissive (%.3f %.3f %.3f) blend %u type %u two_sided %d",
                         static_cast<unsigned long long>(inst.nodeid), range.material, has ? "" : " (default)", m.albedo_factor.r,
                         m.albedo_factor.g, m.albedo_factor.b, m.albedo_texture, w, h, srgb, mean[0], mean[1], mean[2],
                         m.emissive_factor.r, m.emissive_factor.g, m.emissive_factor.b, m.blend_mode, m.material_type,
                         m.two_sided ? 1 : 0);
            }
        }
    }
}

Result<std::vector<gpu::Material>> material_table(const bakes::BakeInputs& in) {
    using R = std::vector<gpu::Material>;
    const auto texture = [&](u32 index) { return index < in.textures.size() ? index : bakes::kNoIndex; };
    const auto pack = [&](const bakes::BakeMaterial& m, bakes::AlphaMode mode) {
        gpu::Material out{};
        out.albedo_tex = texture(m.albedo_texture);
        out.alpha_tex = texture(m.alpha_texture);
        out.emissive_tex = texture(m.emissive_texture);
        out.flags = static_cast<u32>(mode) | (m.two_sided ? kMaterialTwoSided : 0u)
                    | (m.emissive_vertex_colour ? kMaterialVertexColour : 0u)
                    | (bakes::passes_light(m) ? kMaterialPassThrough : 0u);
        out.albedo[0] = m.albedo_factor.r; out.albedo[1] = m.albedo_factor.g; out.albedo[2] = m.albedo_factor.b;
        out.alpha_cutoff = m.alpha_cutoff;
        out.emissive[0] = m.emissive_factor.r; out.emissive[1] = m.emissive_factor.g;
        out.emissive[2] = m.emissive_factor.b;
        out.uv_scale[0] = m.uv_scale.x; out.uv_scale[1] = m.uv_scale.y;
        out.uv_offset[0] = m.uv_offset.x; out.uv_offset[1] = m.uv_offset.y;
        return out;
    };
    R table;
    table.reserve(in.materials.size() + 1);
    for (std::size_t i = 0; i < in.materials.size(); ++i) {
        const bakes::BakeMaterial& m = in.materials[i];
        const std::optional<bakes::AlphaMode> mode = bakes::alpha_class(m.blend_mode, m.material_type);
        if (!mode)
            return fail<R>(refusal("Material " + std::to_string(i) + " has blend mode " + std::to_string(m.blend_mode)
                                   + ", which has no bake class."));
        table.push_back(pack(m, *mode));
    }
    table.push_back(pack(bakes::BakeMaterial{}, bakes::AlphaMode::Opaque));   // ranges without a material
    log_new_instance_materials(in);
    return table;
}

u32 transport_flags(const bakes::BakeInputs& in, const bakes::LightTree& tree) {
    const bakes::LightAssignment& a = in.assignment;
    u32 flags = 0;
    if (a.ambient != bakes::AmbientModel::None) flags |= kTransportAmbient;
    if (a.ambient == bakes::AmbientModel::ShortRangeSky) flags |= kTransportAmbientShortRange;
    if (a.emissive.route == bakes::LightRoute::InGi) flags |= kTransportEmissive;
    const bool in_gi_light = std::any_of(tree.lights.begin(), tree.lights.end(), [](const gpu::Light& l) {
        return ((l.bits >> 8) & 0xFFu) == static_cast<u32>(bakes::LightRoute::InGi);
    });
    if (in_gi_light) flags |= kTransportDirectAtTexel;
    if (in.quality == bakes::BakeQuality::Final) flags |= kTransportWeighLights;   // too slow for a preview
    return flags;
}

f32 luminance(bakes::Rgb c) {
    return 0.2126f * std::fabs(c.r) + 0.7152f * std::fabs(c.g) + 0.0722f * std::fabs(c.b);
}

// codecs::law_vertex_colour without the placement term (BakeInstance carries none): saturate(c)^2.2.
Vec3 linear_vertex_colour(u32 rgba8) {
    const auto channel = [](u32 v) { return std::pow((v & 0xFFu) / 255.f, 2.2f); };
    return {channel(rgba8), channel(rgba8 >> 8), channel(rgba8 >> 16)};
}

Vec3 world_point(const bakes::Affine3x4& w, Vec3 p) {
    return {w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3],
            w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
            w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
}

struct Box {
    Vec3 lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
    void grow(Vec3 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    void grow(const Box& b) { if (b.lo.x <= b.hi.x) { grow(b.lo); grow(b.hi); } }
    Vec3 centre() const { return {0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z)}; }
    Vec3 extent() const { return {hi.x - lo.x, hi.y - lo.y, hi.z - lo.z}; }
};

// The emissive NEE tables: one cluster per (TLAS row, geometry) whose material emits. Additive
// geometry never stops a path ray, so NEE is the only estimator of its emission (sample_emissive
// gives it MIS weight 1; GI_PARITY round 2 F2: arena's team panels). A cluster's power is the material's emissive
// luminance times its map's mean times its world area; triangles are picked by area, so the NEE
// density on a cluster is uniform, pdf_area = P(cluster) / area.
struct EmissiveBuild {
    std::vector<gpu::EmissiveNode> nodes;
    std::vector<gpu::EmissiveCluster> clusters;
    std::vector<gpu::EmissiveTri> tris;
    std::vector<u32> lookup;   // [row] -> block base or kNoIndex; block[geometry] -> cluster or kNoIndex
    std::vector<Box> bounds;   // per cluster
    std::vector<f32> power;    // per cluster
};

u32 build_emissive_node(EmissiveBuild& b, std::span<u32> items, u32 trail, u32 depth) {
    const u32 index = static_cast<u32>(b.nodes.size());
    b.nodes.emplace_back();
    Box box;
    f32 power = 0;
    for (const u32 c : items) { box.grow(b.bounds[c]); power += b.power[c]; }
    gpu::EmissiveNode node{};
    const Vec3 c = box.centre(), e = box.extent();
    node.centre[0] = c.x; node.centre[1] = c.y; node.centre[2] = c.z;
    node.radius = 0.5f * std::sqrt(e.x * e.x + e.y * e.y + e.z * e.z);
    node.power = power;
    if (items.size() == 1) {
        node.a = items[0] | kBakeLeafFlag;
        b.clusters[items[0]].trail = trail;
        b.clusters[items[0]].depth = depth;
        b.nodes[index] = node;
        return index;
    }
    Box centres;
    for (const u32 k : items) centres.grow(b.bounds[k].centre());
    const Vec3 spread = centres.extent();
    const int axis = spread.x >= spread.y && spread.x >= spread.z ? 0 : spread.y >= spread.z ? 1 : 2;
    const auto key = [&](u32 k) { const Vec3 m = b.bounds[k].centre(); return axis == 0 ? m.x : axis == 1 ? m.y : m.z; };
    const std::size_t half = items.size() / 2;
    std::nth_element(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(half), items.end(),
                     [&](u32 l, u32 r) { return key(l) < key(r); });
    node.a = build_emissive_node(b, items.first(half), trail, depth + 1);
    node.b = build_emissive_node(b, items.subspan(half), trail | (1u << depth), depth + 1);
    b.nodes[index] = node;
    return index;
}

Result<EmissiveBuild> emissive_sampler(const bakes::BakeInputs& in, std::span<const TlasRow> rows,
                                       std::span<const MeshLayout> meshes) {
    using R = Result<EmissiveBuild>;
    EmissiveBuild b;
    std::vector<f32> map_mean(in.textures.size(), -1.f);
    std::vector<f32> weight(in.materials.size(), 0.f);   // emitted luminance per unit area
    for (std::size_t i = 0; i < in.materials.size(); ++i) {
        const bakes::BakeMaterial& m = in.materials[i];
        const f32 factor = luminance(m.emissive_factor);
        if (factor == 0.f) continue;
        f32 mean = 1.f;
        if (m.emissive_texture < in.textures.size()) {
            f32& cached = map_mean[m.emissive_texture];
            if (cached < 0.f) cached = bakes::mean_texture_luminance(in.textures[m.emissive_texture]);
            mean = cached;
        }
        weight[i] = factor * mean;
    }
    b.lookup.assign(rows.size(), bakes::kNoIndex);
    const std::vector<f32> tier_gain = bakes::lod_emission_gains(in);
    for (u32 r = 0; r < rows.size(); ++r) {
        if (rows[r].instance == bakes::kNoIndex) continue;
        const bakes::BakeInstance& inst = in.instances[rows[r].instance];
        // A coarse LOD tier is never hit: its near tier emits for it (Instance::emission_gain).
        if (!in.refs[inst.first_ref + rows[r].ref].occluder || (inst.flags & bakes::kNoEmission) != 0) continue;
        const bakes::BakeMesh& mesh = in.meshes[rows[r].mesh];
        const bakes::Affine3x4& world = inst.world;
        const std::array<f32, 3> tint = bakes::instance_colour_term(inst.colour);
        const f32 tint_luminance = 0.2126f * tint[0] + 0.7152f * tint[1] + 0.0722f * tint[2];
        u32 geometry = 0;
        for (const bakes::MaterialRange& range : mesh.ranges) {
            if (range.index_count == 0) continue;
            const u32 local = geometry++;
            if (range.material >= weight.size() || weight[range.material] == 0.f) continue;
            f32 colour = 1.f;
            if (in.materials[range.material].emissive_vertex_colour && !mesh.colour0.empty()) {
                double sum = 0;
                for (u32 i = range.first_index; i < range.first_index + range.index_count; ++i) {
                    const Vec3 c = linear_vertex_colour(mesh.colour0[mesh.indices[i]]);
                    sum += 0.2126 * c.x + 0.7152 * c.y + 0.0722 * c.z;
                }
                colour = static_cast<f32>(sum / range.index_count);
            }
            if (in.materials[range.material].emissive_vertex_colour) colour *= tint_luminance;
            if (colour == 0.f) continue;
            gpu::EmissiveCluster cluster{r, local, static_cast<u32>(b.tris.size()), 0, 0.f, 0, 0, 0};
            Box box;
            double area = 0;
            for (u32 i = range.first_index; i + 2 < range.first_index + range.index_count; i += 3) {
                const Vec3 p0 = world_point(world, mesh.positions[mesh.indices[i]]);
                const Vec3 p1 = world_point(world, mesh.positions[mesh.indices[i + 1]]);
                const Vec3 p2 = world_point(world, mesh.positions[mesh.indices[i + 2]]);
                const Vec3 e1{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, e2{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
                const Vec3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                area += 0.5 * std::sqrt(double(n.x) * n.x + double(n.y) * n.y + double(n.z) * n.z);
                box.grow(p0); box.grow(p1); box.grow(p2);
                // The running area goes in cdf; it is normalised once the cluster's total is known.
                b.tris.push_back({r, local, (i - range.first_index) / 3, static_cast<f32>(area)});
            }
            cluster.tri_count = static_cast<u32>(b.tris.size()) - cluster.tri_first;
            if (!(area > 0)) { b.tris.resize(cluster.tri_first); continue; }
            for (u32 t = cluster.tri_first; t < b.tris.size(); ++t) b.tris[t].cdf = static_cast<f32>(b.tris[t].cdf / area);
            b.tris.back().cdf = 1.f;
            cluster.area = static_cast<f32>(area);
            if (b.lookup[r] == bakes::kNoIndex) {
                b.lookup[r] = static_cast<u32>(b.lookup.size());
                b.lookup.resize(b.lookup.size() + meshes[rows[r].mesh].geometry_count, bakes::kNoIndex);
            }
            b.lookup[b.lookup[r] + local] = static_cast<u32>(b.clusters.size());
            b.clusters.push_back(cluster);
            b.bounds.push_back(box);
            b.power.push_back(weight[range.material] * colour * tier_gain[rows[r].instance] * cluster.area);
        }
    }
    if (b.clusters.empty()) return b;
    if (b.clusters.size() > (1u << 30)) return fail<EmissiveBuild>(refusal("The level has more emissive clusters than the NEE tree holds."));
    std::vector<u32> items(b.clusters.size());
    for (u32 i = 0; i < items.size(); ++i) items[i] = i;
    b.nodes.reserve(2 * items.size() - 1);
    build_emissive_node(b, items, 0, 0);
    return R(std::move(b));
}

}  // namespace

Status DxrBaker::prepare_gi(const bakes::BakeInputs& in, const bakes::LightTree& tree) {
    Impl& s = *impl_;
    GiScene& gi = s.gi;
    ID3D12Device5* d = s.device.get();
    if (s.rows.empty()) return Status({refusal("prepare_gi() needs a prepared scene.")});
    if (in.assignment.bounces < 1 || in.assignment.bounces > 4)
        return Status({refusal("The GI pass takes 1 to 4 bounces, not " + std::to_string(in.assignment.bounces) + ".")});
    if (!tree.emissive_tris.empty())
        return Status({refusal("The light tree holds emissive clusters, which the GI pass does not sample yet.")});

    Result<std::vector<gpu::Material>> materials = material_table(in);
    if (!materials.ok()) return Status(diags(materials.diagnostics()));
    Result<EmissiveBuild> emissive = emissive_sampler(in, s.rows, s.meshes);
    if (!emissive.ok()) return Status(diags(emissive.diagnostics()));
    const EmissiveBuild& e = emissive.value();

    std::vector<u32> texture_table;
    std::vector<u32> texels;
    for (const bakes::BakeTexture& t : in.textures) {
        if (t.width == 0 || t.height == 0 || t.rgba8.size() != u64{t.width} * t.height * 4)
            return Status({refusal("A hit texture's texels do not match its size.")});
        texture_table.insert(texture_table.end(), {static_cast<u32>(texels.size()), t.width, t.height, t.srgb ? 1u : 0u});
        const std::size_t first = texels.size();
        texels.resize(first + u64{t.width} * t.height);
        std::memcpy(texels.data() + first, t.rgba8.data(), t.rgba8.size());
    }

    HRESULT hr = S_OK;
    if (!gi.pso) {
        hr = d->CreateRootSignature(0, kBakeGiTileCs, sizeof kBakeGiTileCs, IID_PPV_ARGS(gi.rs.put()));
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = gi.rs.get();
        desc.CS = {kBakeGiTileCs, sizeof kBakeGiTileCs};
        if (SUCCEEDED(hr)) hr = dx::create_pipeline(d, "bake-gi", &desc, IID_PPV_ARGS(gi.pso.put()));
        if (FAILED(hr)) return Status({failure("Creating the GI pipeline", hr)});
    }

    Queue& q = s.compute;
    std::vector<Buffer> staging;
    if (FAILED(hr = q.begin(0))) return Status({failure("Recording the GI uploads", hr)});
    const auto upload = [&](const void* data, u64 bytes, Buffer& dst) {
        if (FAILED(hr) || bytes == 0) return;
        hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, dst);
        Buffer stage;
        if (SUCCEEDED(hr))
            hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_GENERIC_READ, stage);
        if (SUCCEEDED(hr)) hr = write_upload(stage, data, bytes);
        if (SUCCEEDED(hr)) q.list->CopyBufferRegion(dst.resource.get(), 0, stage.resource.get(), 0, bytes);
        staging.push_back(std::move(stage));
    };
    const auto bytes_of = [](const auto& v) { return v.size() * sizeof(v[0]); };
    upload(materials.value().data(), bytes_of(materials.value()), gi.materials);
    const std::vector<gpu::Light> lights = with_fixtures(tree.lights, s.fixture_boxes);
    upload(lights.data(), bytes_of(lights), gi.lights);
    upload(tree.nodes.data(), bytes_of(tree.nodes), gi.nodes);
    upload(tree.emitters.data(), bytes_of(tree.emitters), gi.emitters);
    upload(tree.directional.data(), bytes_of(tree.directional), gi.directional);
    upload(tree.regions.data(), bytes_of(tree.regions), gi.light_regions);
    upload(texture_table.data(), bytes_of(texture_table), gi.texture_table);
    upload(texels.data(), bytes_of(texels), gi.texture_texels);
    upload(e.nodes.data(), bytes_of(e.nodes), gi.emissive_nodes);
    upload(e.clusters.data(), bytes_of(e.clusters), gi.emissive_clusters);
    upload(e.tris.data(), bytes_of(e.tris), gi.emissive_tris);
    upload(e.lookup.data(), bytes_of(e.lookup), gi.emissive_lookup);
    std::vector<u32> colours;
    for (std::size_t m = 0; m < in.meshes.size(); ++m) {
        const bakes::BakeMesh& mesh = in.meshes[m];
        const u32 base = s.meshes[m].vertex_base;
        if (colours.size() < u64{base} + mesh.vertex_count) colours.resize(u64{base} + mesh.vertex_count, 0xFFFFFFFFu);
        if (mesh.colour0.size() == mesh.vertex_count) std::copy(mesh.colour0.begin(), mesh.colour0.end(), colours.begin() + base);
    }
    upload(colours.data(), bytes_of(colours), gi.vertex_colours);
    if (FAILED(hr)) return Status({failure("Uploading the GI tables", hr)});
    if (Status done = q.finish_keeping(staging); !done.ok()) return done;

    gi.material_count = static_cast<u32>(in.materials.size());
    gi.node_count = static_cast<u32>(tree.nodes.size());
    gi.directional_count = static_cast<u32>(tree.directional.size());
    gi.emissive_node_count = static_cast<u32>(e.nodes.size());
    gi.emissive_cluster_count = static_cast<u32>(e.clusters.size());
    gi.flags = transport_flags(in, tree);
    gi.bounces = in.assignment.bounces;
    const bool sky = in.assignment.ambient != bakes::AmbientModel::None;
    gi.ambient[0] = sky ? in.assignment.ambient_radiance.r : 0.f;
    gi.ambient[1] = sky ? in.assignment.ambient_radiance.g : 0.f;
    gi.ambient[2] = sky ? in.assignment.ambient_radiance.b : 0.f;
    gi.ambient_range = kAoRadius;
    gi.ground_ratio[0] = in.assignment.ground_ratio.r;
    gi.ground_ratio[1] = in.assignment.ground_ratio.g;
    gi.ground_ratio[2] = in.assignment.ground_ratio.b;
    // Empty tables stay unbound: the counts keep the shader from reading them.
    gi.lights_bound = !tree.lights.empty();
    gi.nodes_bound = !tree.nodes.empty();
    gi.emitters_bound = !tree.emitters.empty();
    gi.directional_bound = !tree.directional.empty();
    gi.regions_bound = !tree.regions.empty();
    gi.textures_bound = !texture_table.empty();
    gi.ready = true;
    return {};
}

// ECHO_BAKE_MUTANT=new-hit-no-light / new-hit-ends / new-hit-black / new-hit-no-nee / after-new-no-light / after-new-no-hit-emission /
// after-new-no-crossed / after-new-no-nee: bake_transport.hlsli's diagnostics at path
// vertices on added placements, for attributing an added placement's bounce by term.
static u32 new_hit_mutant_flags() {
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || value == nullptr) return 0;
    const std::string name = value;
    std::free(value);
    if (name == "new-hit-no-light") return kTransportNewHitNoLight;
    if (name == "new-hit-ends") return kTransportNewHitEnds;
    if (name == "new-hit-black") return kTransportNewHitBlack;
    if (name == "new-hit-no-nee") return kTransportNewHitNoNee;
    if (name == "after-new-no-light") return kTransportAfterNewNoLight;
    if (name == "after-new-no-hit-emission") return kTransportAfterNewNoHitEmission;
    if (name == "after-new-no-crossed") return kTransportAfterNewNoCrossed;
    if (name == "after-new-no-nee") return kTransportAfterNewNoNee;
    return 0;
}

static u32 run_flags(const GiScene& gi) {
    u32 flags = gi.flags | (gi.firefly_clamp ? kTransportFireflyClamp : 0u) | new_hit_mutant_flags();
    if ((flags & kTransportEmissive) == 0 || gi.emissive_node_count == 0) return flags;
    if (gi.emissive_sampling != EmissiveSampling::BsdfOnly) flags |= kTransportEmissiveNee;
    if (gi.emissive_sampling == EmissiveSampling::MisWithoutNee) flags |= kTransportNeeDropped;
    return flags;
}

TransportConstants transport_constants(const GiScene& gi, bool volume_probes) {
    TransportConstants t{gi.material_count, gi.node_count, gi.directional_count, run_flags(gi),
                         {gi.ambient[0], gi.ambient[1], gi.ambient[2]}, gi.emissive_node_count, gi.ambient_range,
                         {gi.ambient[0], gi.ambient[1], gi.ambient[2]}};
    if (volume_probes)
        for (int c = 0; c < 3; ++c) t.ambient_below[c] = gi.ambient[c] * gi.ground_ratio[c];
    return t;
}

u32 DxrBaker::gi_rays_per_sample() const noexcept {
    const GiScene& gi = impl_->gi;
    const u32 flags = run_flags(gi);
    return 2 * gi.bounces + ((flags & kTransportDirectAtTexel) != 0 ? 1 : 0)
           + ((flags & kTransportEmissiveNee) != 0 && (flags & kTransportNeeDropped) == 0 ? gi.bounces : 0);
}

void DxrBaker::set_emissive_sampling(EmissiveSampling mode) noexcept { impl_->gi.emissive_sampling = mode; }
void DxrBaker::set_firefly_clamp(bool on) noexcept { impl_->gi.firefly_clamp = on; }

// Binds the GI pass's tables. The tagged pass shares the root signature's layout and takes the tag buffer
// where the untagged one writes its emitter share.
template <class BakerImpl>   // DxrBaker::Impl, which is private
static void bind_gi(BakerImpl& s, ID3D12GraphicsCommandList4* list, const gpu::TileConstants& c, ID3D12PipelineState* pso,
                    ID3D12RootSignature* rs, const Buffer& second_uav) {
    const GiScene& gi = s.gi;
    const TransportConstants transport = transport_constants(gi, false);
    const auto srv = [&](const Buffer& b, bool bound) { return bound ? b.gpu() : s.dummy_srv.gpu(); };
    list->SetPipelineState(pso);
    list->SetComputeRootSignature(rs);
    list->SetComputeRoot32BitConstants(kGiTile, 8, &c, 0);
    list->SetComputeRoot32BitConstants(kGiTransport, kTransportConstantWords, &transport, 0);
    list->SetComputeRootShaderResourceView(kGiScene, s.tlas.gpu());
    list->SetComputeRootShaderResourceView(kGiVertices, s.vertices.gpu());
    list->SetComputeRootShaderResourceView(kGiIndices, s.indices.gpu());
    list->SetComputeRootShaderResourceView(kGiGeometries, s.geometries.gpu());
    list->SetComputeRootShaderResourceView(kGiInstances, s.instances.gpu());
    list->SetComputeRootShaderResourceView(kGiTexels, s.texels.gpu());
    // A level with nothing static uploads no materials or vertex colours; its placeholder row is never hit.
    list->SetComputeRootShaderResourceView(kGiMaterials, srv(gi.materials, gi.materials.resource.get() != nullptr));
    list->SetComputeRootShaderResourceView(kGiLights, srv(gi.lights, gi.lights_bound));
    list->SetComputeRootShaderResourceView(kGiNodes, srv(gi.nodes, gi.nodes_bound));
    list->SetComputeRootShaderResourceView(kGiEmitters, srv(gi.emitters, gi.emitters_bound));
    list->SetComputeRootShaderResourceView(kGiDirectional, srv(gi.directional, gi.directional_bound));
    list->SetComputeRootShaderResourceView(kGiTextureTable, srv(gi.texture_table, gi.textures_bound));
    list->SetComputeRootShaderResourceView(kGiTextureTexels, srv(gi.texture_texels, gi.textures_bound));
    const bool emissive = gi.emissive_node_count > 0;
    list->SetComputeRootShaderResourceView(kGiEmissiveNodes, srv(gi.emissive_nodes, emissive));
    list->SetComputeRootShaderResourceView(kGiEmissiveClusters, srv(gi.emissive_clusters, emissive));
    list->SetComputeRootShaderResourceView(kGiEmissiveTris, srv(gi.emissive_tris, emissive));
    list->SetComputeRootShaderResourceView(kGiEmissiveLookup, srv(gi.emissive_lookup, emissive));
    list->SetComputeRootShaderResourceView(kGiVertexColours, srv(gi.vertex_colours, gi.vertex_colours.resource.get() != nullptr));
    list->SetComputeRootUnorderedAccessView(kGiAccum, s.accum.gpu());
    list->SetComputeRootShaderResourceView(kGiPointSamples, srv(s.point_samples, s.point_samples_bound));
    list->SetComputeRootUnorderedAccessView(kGiDirect, second_uav.gpu());
    list->SetComputeRootShaderResourceView(kGiLightRegions, srv(gi.light_regions, gi.regions_bound));
}
u32 DxrBaker::emissive_clusters() const noexcept { return impl_->gi.emissive_cluster_count; }

Result<TileRun> DxrBaker::run_gi_tiles(u32 set, u32 samples, u32 seed, BakeProgress& progress,
                                       const std::atomic<bool>& cancel) {
    Impl& s = *impl_;
    if (!s.gi.ready) return fail<TileRun>(refusal("run_gi_tiles() needs prepare_gi() on this scene."));
    const HRESULT hr = ensure_buffer(s.device.get(), D3D12_HEAP_TYPE_DEFAULT, u64{kSetSize} * kSetSize * sizeof(gpu::DirectAccum),
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, s.emitted);
    if (FAILED(hr)) return fail<TileRun>(failure("Allocating the GI emitter accumulators", hr));
    return s.run_tiles("gi", set, samples, progress, cancel, [&s, seed](ID3D12GraphicsCommandList4* list,
                                                                gpu::TileConstants& c) {
        const GiScene& gi = s.gi;
        c.bounces = gi.bounces;
        c.pass = kGiPass;
        c.flags = seed;
        bind_gi(s, list, c, gi.pso.get(), gi.rs.get(), s.emitted);
    });
}

Result<std::vector<f32>> DxrBaker::run_gi_tag(u32 set, std::span<const u32> slots, u32 slot_count, u32 sources, u32 material_base,
                                              u32 samples, u32 seed, BakeProgress& progress, const std::atomic<bool>& cancel) {
    using R = std::vector<f32>;
    Impl& s = *impl_;
    GiScene& gi = s.gi;
    if (!gi.ready) return fail<R>(refusal("run_gi_tag() needs prepare_gi() on this scene."));
    if (slots.size() != kTagHeaderWords) return fail<R>(refusal("run_gi_tag() takes one slot per texel of a set."));
    if (slot_count > kTagHeaderWords) return fail<R>(refusal("run_gi_tag() takes at most one slot per texel of a set."));
    const u64 data_words = u64{slot_count} * sources * 3;
    if (data_words > (u64{1} << 29)) return fail<R>(refusal("The tag channels exceed 2 GB; tag fewer texels per run."));
    ID3D12Device5* d = s.device.get();
    HRESULT hr = S_OK;
    if (!gi.tag_pso) {
        hr = d->CreateRootSignature(0, kBakeGiTagCs, sizeof kBakeGiTagCs, IID_PPV_ARGS(gi.tag_rs.put()));
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = gi.tag_rs.get();
        desc.CS = {kBakeGiTagCs, sizeof kBakeGiTagCs};
        if (SUCCEEDED(hr)) hr = dx::create_pipeline(d, "bake-gi-tag", &desc, IID_PPV_ARGS(gi.tag_pso.put()));
        if (FAILED(hr)) return fail<R>(failure("Creating the tagged GI pipeline", hr));
    }
    const u64 bytes = (kTagHeaderWords + data_words) * sizeof(u32);
    std::vector<u32> init(kTagHeaderWords + data_words, 0u);
    if (const std::string refused = tag_texel_list(slots, slot_count, std::span(init).first(slot_count)); !refused.empty())
        return fail<R>(refusal("run_gi_tag(): " + refused + "."));
    Buffer stage;
    hr = ensure_buffer(d, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, gi.tag);
    if (SUCCEEDED(hr)) hr = make_buffer(d, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, stage);
    if (SUCCEEDED(hr)) hr = write_upload(stage, init.data(), bytes);
    if (SUCCEEDED(hr)) hr = s.compute.begin(0);
    if (FAILED(hr)) return fail<R>(failure("Uploading the tag slots", hr));
    s.compute.list->CopyBufferRegion(gi.tag.resource.get(), 0, stage.resource.get(), 0, bytes);
    if (Status done = s.compute.finish_keeping(stage); !done.ok()) return Result<R>(diags(done.diagnostics()));
    init = {};

    // The tiles walk the slot list, not the set: a thread per sampled texel.
    const u32 set_texels = std::exchange(s.active_texels, slot_count);
    Result<TileRun> run = s.run_tiles("gi-tag", set, samples, progress, cancel, [&s, seed, sources, material_base](
                                                                                   ID3D12GraphicsCommandList4* list, gpu::TileConstants& c) {
        c.bounces = s.gi.bounces;
        c.pass = sources * 3;
        c.set = material_base;
        c.flags = seed;
        bind_gi(s, list, c, s.gi.tag_pso.get(), s.gi.tag_rs.get(), s.gi.tag);
    });
    s.active_texels = set_texels;
    if (!run.ok()) return Result<R>(diags(run.diagnostics()));

    const u64 data_bytes = data_words * sizeof(f32);
    R out(data_words);
    if (data_bytes == 0) return out;
    hr = ensure_buffer(d, D3D12_HEAP_TYPE_READBACK, data_bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, gi.tag_readback);
    if (SUCCEEDED(hr)) hr = s.compute.begin(0);
    if (FAILED(hr)) return fail<R>(failure("Reading the tag channels", hr));
    s.compute.list->CopyBufferRegion(gi.tag_readback.resource.get(), 0, gi.tag.resource.get(), kTagHeaderWords * sizeof(u32), data_bytes);
    if (Status done = s.compute.finish(); !done.ok()) return Result<R>(diags(done.diagnostics()));
    if (FAILED(hr = read_back(gi.tag_readback, out.data(), data_bytes))) return fail<R>(failure("Reading the tag channels", hr));
    return out;
}

Status DxrBaker::set_texels(u32 set, std::span<const gpu::Texel> texels) {
    Impl& s = *impl_;
    const u64 capacity = u64{kSetSize} * kSetSize;
    if (texels.size() > capacity) return Status({refusal("More texels than a set holds.")});
    std::vector<gpu::Texel> all(capacity);
    std::copy(texels.begin(), texels.end(), all.begin());
    for (std::size_t i = texels.size(); i < all.size(); ++i) all[i].instance = bakes::kNoIndex;
    Buffer stage;
    HRESULT hr = make_buffer(s.device.get(), D3D12_HEAP_TYPE_UPLOAD, capacity * sizeof(gpu::Texel),
                             D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, stage);
    if (SUCCEEDED(hr)) hr = write_upload(stage, all.data(), capacity * sizeof(gpu::Texel));
    if (SUCCEEDED(hr)) hr = s.compute.begin(0);
    if (FAILED(hr)) return Status({failure("Uploading test texels", hr)});
    s.compute.list->CopyBufferRegion(s.texels.resource.get(), 0, stage.resource.get(), 0, capacity * sizeof(gpu::Texel));
    if (Status done = s.compute.finish_keeping(stage); !done.ok()) return done;
    s.gbuffer_set = set;
    s.active_texels = kSetSize * kSetSize;
    return {};
}

}  // namespace echo::render::bake
