#include <echo/renderer/volume_scene.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/renderer/lightmap_scene.hpp>

#include "internal/bake_routes.hpp"

namespace echo::render {
namespace {

constexpr u32 kR11G11B10Float = 26;   // DXGI_FORMAT_R11G11B10_FLOAT, the k_irradiance format (BK1)
constexpr u32 kBc4Unorm = 80;         // the dirshadow / lightshadow volumes

VolumeScene refused(std::string why) {
    VolumeScene out;
    out.why = std::move(why);
    out.diagnostics.push_back({Severity::Info, "RND.VOLUME.OFF",
                               "dynamic and rowless actors keep the stand-in: " + out.why, "irradiance volumes",
                               std::nullopt});
    return out;
}

bool load_texture(LightmapProvider& provider, u64 name, VolumeTexture3d& out, std::string& why) {
    TextureBlobs          blobs;
    codecs::TextureReader reader;
    std::string           error;
    if (!provider.fetch_texture(static_cast<Symbol64>(name), blobs) || !reader.decode(blobs.resource, blobs.sidecar, error)) {
        why = "a k_irradiance texture did not load" + (error.empty() ? std::string() : ": " + error);
        return false;
    }
    const codecs::TextureResource& texture = reader.resource();
    for (std::size_t i = 0; i < texture.images.size(); ++i) {
        const codecs::TextureImage& image = texture.images[i];
        if (image.level != 0 || image.slice != 0) continue;
        const u64 bytes = u64{image.width} * image.height * image.depth * 4;
        if (texture.dxgi_format != kR11G11B10Float || image.bytes != bytes) break;
        out.width = image.width;
        out.height = image.height;
        out.depth = image.depth;
        out.dxgi_format = texture.dxgi_format;
        const u8* texels = texture.image_data(i);
        out.texels.assign(texels, texels + bytes);
        return true;
    }
    why = "a k_irradiance texture is not a whole R11G11B10_FLOAT 3-D level 0";
    return false;
}

bool load_shadow(LightmapProvider& provider, u64 name, ShadowVolume3d& out, std::string& why) {
    TextureBlobs          blobs;
    codecs::TextureReader reader;
    std::string           error;
    if (!provider.fetch_texture(static_cast<Symbol64>(name), blobs) || !reader.decode(blobs.resource, blobs.sidecar, error)) {
        why = "a baked shadow volume did not load" + (error.empty() ? std::string() : ": " + error);
        return false;
    }
    const codecs::TextureResource& texture = reader.resource();
    for (std::size_t i = 0; i < texture.images.size(); ++i) {
        const codecs::TextureImage& image = texture.images[i];
        if (image.level != 0 || image.slice != 0) continue;
        const u32 blocks_x = (image.width + 3) / 4;
        const u32 blocks_y = (image.height + 3) / 4;
        const u64 slice_bytes = u64{blocks_x} * blocks_y * 8;
        if (texture.dxgi_format != kBc4Unorm || image.depth == 0 || image.bytes != slice_bytes * image.depth) break;
        out.width = image.width;
        out.height = image.height;
        out.depth = image.depth;
        out.values.assign(std::size_t{image.width} * image.height * image.depth, 0.f);
        const u8* blocks = texture.image_data(i);
        f32 decoded[16];
        for (u32 z = 0; z < image.depth; ++z) {
            for (u32 by = 0; by < blocks_y; ++by) {
                for (u32 bx = 0; bx < blocks_x; ++bx) {
                    codecs::decode_bc4_unorm_block(blocks + z * slice_bytes + (u64{by} * blocks_x + bx) * 8, decoded);
                    for (u32 y = by * 4; y < std::min(by * 4 + 4, image.height); ++y) {
                        for (u32 x = bx * 4; x < std::min(bx * 4 + 4, image.width); ++x) {
                            out.values[(std::size_t{z} * image.height + y) * image.width + x] = decoded[(y - by * 4) * 4 + (x - bx * 4)];
                        }
                    }
                }
            }
        }
        return true;
    }
    why = "a baked shadow volume is not a whole BC4_UNORM 3-D level 0";
    return false;
}

bool constant(const ShadowVolume3d& v) {
    return std::all_of(v.values.begin(), v.values.end(), [&](f32 x) { return x == v.values.front(); });
}

// Every volume's (dirshadow, lightshadow) in one RG32F 3-D texture, so the scene pass spends one
// descriptor on them. The game samples each at the irradiance uvw over its own stored size, which
// is block-padded (35x23x79 irradiance, 36x24x79 dirshadow on arena), so the pair cannot ride in the
// irradiance textures. Each block carries a replicated 1-texel border: the atlas's linear filter then
// reads what k_linear_clamp_sampler reads from the game's texture. A constant member (the 4x4x1 stub
// of a volume without that bake) fills its channel at the other's size.
bool build_shadow_atlas(VolumeScene& out, std::string& why) {
    constexpr u32 kR32G32Float = 16;
    u32 width = 0, height = 0, depth = 0;
    out.shadow_boxes.clear();
    for (const std::array<ShadowVolume3d, 2>& pair : out.shadows) {
        const bool flat[2] = {constant(pair[0]), constant(pair[1])};
        if (!flat[0] && !flat[1]
            && (pair[0].width != pair[1].width || pair[0].height != pair[1].height || pair[0].depth != pair[1].depth)) {
            why = "a volume's dirshadow and lightshadow differ in size";
            return false;
        }
        const ShadowVolume3d& shape = flat[0] ? pair[1] : pair[0];
        const bool            both_flat = flat[0] && flat[1];
        const u32             w = both_flat ? 1 : shape.width, h = both_flat ? 1 : shape.height, d = both_flat ? 1 : shape.depth;
        width = std::max(width, w + 2);
        height = std::max(height, h + 2);
        out.shadow_boxes.push_back({static_cast<f32>(depth + 1), static_cast<f32>(w), static_cast<f32>(h), static_cast<f32>(d)});
        depth += d + 2;
    }
    VolumeTexture3d& atlas = out.shadow_atlas;
    atlas.width = width;
    atlas.height = height;
    atlas.depth = depth;
    atlas.dxgi_format = kR32G32Float;
    atlas.texels.assign(std::size_t{width} * height * depth * 8, 0);
    for (std::size_t v = 0; v < out.shadows.size(); ++v) {
        const std::array<f32, 4>& box = out.shadow_boxes[v];
        const u32 w = static_cast<u32>(box[1]), h = static_cast<u32>(box[2]), d = static_cast<u32>(box[3]);
        const u32 z0 = static_cast<u32>(box[0]) - 1;
        const bool flat[2] = {constant(out.shadows[v][0]), constant(out.shadows[v][1])};
        for (u32 z = 0; z < d + 2; ++z) {
            for (u32 y = 0; y < h + 2; ++y) {
                for (u32 x = 0; x < w + 2; ++x) {
                    const u32 sx = std::clamp(x, 1u, w) - 1, sy = std::clamp(y, 1u, h) - 1, sz = std::clamp(z, 1u, d) - 1;
                    for (int k = 0; k < 2; ++k) {
                        const ShadowVolume3d& src = out.shadows[v][k];
                        const f32 value = flat[k] ? src.values.front() : src.values[(std::size_t{sz} * h + sy) * w + sx];
                        std::memcpy(atlas.texels.data() + ((std::size_t{z0 + z} * height + y) * width + x) * 8 + k * 4, &value, 4);
                    }
                }
            }
        }
    }
    return true;
}

const std::unordered_map<u64, Vec3>* centres_for(const VolumeScene& volumes, ClassKind kind) noexcept {
    if (kind == ClassKind::MeshAsset) return &volumes.static_centre;
    if (kind == ClassKind::DynamicMeshAsset) return &volumes.dynamic_centre;
    return nullptr;
}

// Model asset -> centre of the box around every vertex its batches draw. A batch names its model
// through the placements it instances, not `MeshBatch::model_asset`, which the dynamic pass leaves
// 0. Kept across rebinds: an asset's geometry does not change, only new assets need the walk.
void add_model_centres(VolumeScene& volumes, const SceneData& scene, const MeshScene& mesh) {
    struct Box {
        Vec3 lo{std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max()};
        Vec3 hi{-std::numeric_limits<f32>::max(), -std::numeric_limits<f32>::max(), -std::numeric_limits<f32>::max()};
    };
    std::unordered_map<u64, Box> boxes[2];   // static, dynamic
    for (const MeshBatch& batch : mesh.batches) {
        // run_count, not instance_count: an asset's centre is its geometry's, whichever placements draw.
        if (std::max(batch.instance_count, batch.run_count) == 0 || batch.first_instance >= mesh.instances.size()) continue;
        const u32 klass = mesh.instances[batch.first_instance].klass;
        if (klass >= scene.classes.size()) continue;
        const SceneClass& model = scene.classes[klass];
        const auto* centres = centres_for(volumes, model.kind);
        if (centres == nullptr || centres->contains(model.key)) continue;
        Box& box = boxes[model.kind == ClassKind::DynamicMeshAsset][model.key];
        const std::size_t end = std::min<std::size_t>(std::size_t{batch.first_index} + batch.index_count, mesh.indices.size());
        for (std::size_t j = batch.first_index; j < end; ++j) {
            const i64 v = i64{batch.base_vertex} + mesh.indices[j];
            if (v < 0 || static_cast<std::size_t>(v) >= mesh.vertices.size()) continue;
            const f32* p = mesh.vertices[static_cast<std::size_t>(v)].pos;
            box.lo = {std::min(box.lo.x, p[0]), std::min(box.lo.y, p[1]), std::min(box.lo.z, p[2])};
            box.hi = {std::max(box.hi.x, p[0]), std::max(box.hi.y, p[1]), std::max(box.hi.z, p[2])};
        }
    }
    std::unordered_map<u64, Vec3>* targets[2] = {&volumes.static_centre, &volumes.dynamic_centre};
    for (int k = 0; k < 2; ++k) {
        for (const auto& [asset, box] : boxes[k]) {
            if (box.lo.x > box.hi.x) continue;   // no vertex in range: no geometry to light
            (*targets[k])[asset] = {(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f, (box.lo.z + box.hi.z) * 0.5f};
            if (k == 0) {
                const Vec3 half{(box.hi.x - box.lo.x) * 0.5f, (box.hi.y - box.lo.y) * 0.5f, (box.hi.z - box.lo.z) * 0.5f};
                volumes.static_radius[asset] = std::sqrt(half.x * half.x + half.y * half.y + half.z * half.z);
            }
        }
    }
}

u32 volume_of(const VolumeScene& volumes, const SceneData& scene, std::size_t placement) noexcept {
    Vec3 point;
    if (!volume_query_point(volumes, scene, placement, point)) return kNoVolume;
    const GpuInstance& inst = scene.instances[placement];
    if (scene.classes[inst.klass].kind == ClassKind::MeshAsset && (inst.flags & (kInstanceModelRow | kUnscriptedInstanceModelRow | kProbeLitRow)) == 0) return kDefaultIrradiance;
    const i64 picked = select_volume(volumes.candidates, point);
    return picked < 0 ? kNoVolume : static_cast<u32>(picked);
}

struct Sphere {
    Vec3 c;
    f32  r{};
};

// The instance's world sphere: [I] the engine's instance row +96, taken here as the drawn-geometry box's
// circumscribed sphere under the instance transform (radius scaled by its largest axis).
bool static_sphere(const VolumeScene& volumes, const SceneData& scene, std::size_t placement, Sphere& out) noexcept {
    if (!volume_query_point(volumes, scene, placement, out.c)) return false;
    const auto radius = volumes.static_radius.find(scene.classes[scene.instances[placement].klass].key);
    if (radius == volumes.static_radius.end()) return false;
    const f32* w = scene.instances[placement].world;
    const f32  sx = w[0] * w[0] + w[4] * w[4] + w[8] * w[8];
    const f32  sy = w[1] * w[1] + w[5] * w[5] + w[9] * w[9];
    const f32  sz = w[2] * w[2] + w[6] * w[6] + w[10] * w[10];
    out.r = radius->second * std::sqrt(std::max({sx, sy, sz}));
    return true;
}

// The smallest sphere around a and b.
Sphere sphere_union(const Sphere& a, const Sphere& b) noexcept {
    const Vec3 d{b.c.x - a.c.x, b.c.y - a.c.y, b.c.z - a.c.z};
    const f32  d2 = d.x * d.x + d.y * d.y + d.z * d.z;
    if (a.r - b.r > 0.0f && (a.r - b.r) * (a.r - b.r) > d2) return a;
    if (b.r - a.r > 0.0f && (b.r - a.r) * (b.r - a.r) > d2) return b;
    const f32 len = std::sqrt(d2);
    Vec3      dir = d;
    if (len > 0.00000047683716f) dir = {d.x * (1.0f / len), d.y * (1.0f / len), d.z * (1.0f / len)};
    const f32 r = (a.r + len + b.r) * 0.5f;
    return {{a.c.x - dir.x * a.r + r * dir.x, a.c.y - dir.y * a.r + r * dir.y, a.c.z - dir.z * a.r + r * dir.z}, r};
}

// The volume-lit entry a static placement draws in, or 0.
u64 static_entry(const VolumeScene& volumes, const SceneData& scene, std::size_t placement) noexcept {
    const GpuInstance& inst = scene.instances[placement];
    if (inst.klass >= scene.classes.size() || scene.classes[inst.klass].kind != ClassKind::MeshAsset) return 0;
    const auto entry = volumes.static_entry_of_model.find(scene.classes[inst.klass].key);
    if (entry == volumes.static_entry_of_model.end()) return 0;
    const u32 actor = placement < scene.placement_actor.size() ? scene.placement_actor[placement] : SceneData::kNoActor;
    if (actor >= scene.actor_nodeids.size() || !volumes.static_entry_actors.contains(scene.actor_nodeids[actor])) return 0;
    return entry->second;
}

// The engine's per-entry query; a miss binds the default set. Returns
// whether any placement's volume changed.
bool bind_static_entry(VolumeScene& volumes, const SceneData& scene, const std::vector<u32>& placements) noexcept {
    Sphere merged;
    bool   any = false;
    for (const u32 p : placements) {
        Sphere s;
        if (!static_sphere(volumes, scene, p, s)) continue;
        merged = any ? sphere_union(merged, s) : s;
        any = true;
    }
    const i64 picked = any ? select_volume(volumes.candidates, merged.c) : -1;
    const u32 volume = picked < 0 ? kDefaultIrradiance : static_cast<u32>(picked);
    bool changed = false;
    for (const u32 p : placements) {
        u32& bound = volumes.placement_volume[p];
        if (bound == kNoVolume || bound == volume) continue;
        if (bound < kMaxPreviewVolumes) --volumes.placements_lit;
        if (volume < kMaxPreviewVolumes) ++volumes.placements_lit;
        bound = volume;
        changed = true;
    }
    return changed;
}

}  // namespace

bool read_static_volume_entries(VolumeScene& volumes, std::span<const u8> static_instance_table) {
    volumes.static_entry_of_model.clear();
    volumes.static_entry_actors.clear();
    const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(static_instance_table);
    if (!table.ok()) return false;
    for (const codecs::KeyValue64& row : table.value().resource_map) volumes.static_entry_of_model.emplace(row.key, row.value);
    volumes.static_entry_actors.insert(table.value().actor_set.begin(), table.value().actor_set.end());
    return true;
}

bool document_volume_look(const model::Document& doc, LinearRgb& ambient_irradiance, f32& ggx_intensity, std::string& why) {
    for (const model::Resource& resource : doc.resources) {
        if (resource.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto*   body = std::get_if<model::PostProcessBody>(&resource.body);
        LookConstants look;
        if (body == nullptr || !decode_look_constants(body->raw, look, why)) break;
        ambient_irradiance = look.ambient.world_ambient_irradiance();
        ggx_intensity = look.ambient.ggx_irradiance;
        return true;
    }
    why = "the level carries no decodable post-process settings, so k_world_ambient_irradiance is unknown";
    return false;
}

u64 volume_texels_fnv1a(const VolumeScene& volumes) {
    u64 hash = 0xcbf29ce484222325ull;
    for (const auto& set : volumes.textures)
        for (const VolumeTexture3d& t : set)
            for (const u8 b : t.texels) hash = (hash ^ b) * 0x100000001b3ull;
    return hash;
}

VolumeScene build_volume_scene(const model::Document& doc, const SceneData& scene, const MeshScene& mesh,
                               LightmapProvider& provider) {
    std::vector<u8> bytes;
    if (!provider.fetch_scene(bytes)) return refused("the level's scene resource is not available");
    // The engine picks a dynamic's volume across every loaded level's set, so the sub-levels loaded
    // under this level contribute theirs: mpl_combat_gauss carries none, its four sections do. [I] the
    // level mask it tests (+2284 & a4) is not traced, so every sub-level counts, and the parent level
    // (loaded too) is left out until that mask says it takes part.
    std::vector<std::vector<u8>> scenes{std::move(bytes)};
    provider.fetch_companion_scenes(scenes);
    std::vector<codecs::IrradianceVolumesData> blocks;
    std::size_t                                volume_count = 0;
    for (std::size_t k = 0; k < scenes.size(); ++k) {
        const Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(scenes[k]);
        if (!decoded.ok()) return refused(k == 0 ? "the level's scene resource did not decode" : "a companion level's scene resource did not decode");
        if (decoded.value().irradiance_volumes.empty()) continue;
        Result<codecs::IrradianceVolumesData> block = codecs::decode_irradiance_volumes(decoded.value().irradiance_volumes);
        if (!block.ok()) return refused(k == 0 ? "the level's irradiance-volume block did not decode" : "a companion level's irradiance-volume block did not decode");
        volume_count += block.value().volumes.size();
        blocks.push_back(std::move(block.value()));
    }
    if (volume_count == 0) return refused("the level carries no irradiance volumes");
    if (volume_count > kMaxPreviewVolumes) {
        return refused(std::to_string(volume_count) + " irradiance volumes exceed the preview's "
                       + std::to_string(kMaxPreviewVolumes));
    }

    VolumeScene out;
    std::string why;
    if (!document_volume_look(doc, out.world_ambient_irradiance, out.ggx_irradiance_intensity, why)) return refused(why);
    for (const codecs::IrradianceVolumesData& data : blocks) {
        for (std::size_t index = 0; index < data.volumes.size(); ++index) {
            const codecs::IrradianceVolume& v = data.volumes[index];
            out.candidates.push_back({volume_world_to_unit(v.center, v.rotation, v.half_extents), v.half_extents,
                                      volume_density({v.xstep, v.ystep, v.zstep})});
            std::array<VolumeTexture3d, 4>& set = out.textures.emplace_back();
            for (u32 k = 0; k < kVolumeTexturesPerVolume; ++k) {
                const u64 slot = v.textureoffset + k;
                if (slot >= data.texturenames.size()) return refused("a volume names a k_irradiance texture past the name table");
                if (!load_texture(provider, data.texturenames[slot], set[k], why)) return refused(why);
            }
            std::array<ShadowVolume3d, 2>& shadow = out.shadows.emplace_back();
            if (!load_shadow(provider, data.dirshadowvolumenames[index], shadow[0], why)
                || !load_shadow(provider, data.lightshadowvolumenames[index], shadow[1], why)) {
                return refused(why);
            }
        }
    }
    if (!build_shadow_atlas(out, why)) return refused(why);
    std::vector<u8> table, pool;
    if ((document_lightmap_tables(doc, table, pool) || provider.fetch_static_instances(table)) && !read_static_volume_entries(out, table)) {
        out.diagnostics.push_back({Severity::Warning, "RND.VOLUME.STATIC",
                                   "the static-instance table did not decode; every static keeps the default irradiance",
                                   "irradiance volumes", std::nullopt});
    }
    bind_volume_placements(out, scene, mesh);
    out.diagnostics.push_back({Severity::Info, "RND.VOLUME.ON",
                               std::to_string(out.placements_lit) + " placements lit from "
                                   + std::to_string(out.candidates.size()) + " irradiance volumes",
                               "irradiance volumes", std::nullopt});
    return out;
}

bool volume_query_point(const VolumeScene& volumes, const SceneData& scene, std::size_t placement, Vec3& out) noexcept {
    if (placement >= scene.instances.size()) return false;
    const GpuInstance& inst = scene.instances[placement];
    if (inst.klass >= scene.classes.size()) return false;
    const auto* centres = centres_for(volumes, scene.classes[inst.klass].kind);
    if (centres == nullptr) return false;
    const auto centre = centres->find(scene.classes[inst.klass].key);
    if (centre == centres->end()) return false;
    const Vec3  c = centre->second;
    const f32*  w = inst.world;
    out = {w[0] * c.x + w[1] * c.y + w[2] * c.z + w[3],
           w[4] * c.x + w[5] * c.y + w[6] * c.z + w[7],
           w[8] * c.x + w[9] * c.y + w[10] * c.z + w[11]};
    return true;
}

void bind_volume_placements(VolumeScene& volumes, const SceneData& scene, const MeshScene& mesh) {
    if (!volumes.active()) return;
    add_model_centres(volumes, scene, mesh);
    volumes.placement_volume.assign(scene.instances.size(), kNoVolume);
    volumes.placements_lit = 0;
    for (std::size_t p = 0; p < scene.instances.size(); ++p) {
        volumes.placement_volume[p] = volume_of(volumes, scene, p);
        if (volumes.placement_volume[p] < kMaxPreviewVolumes) ++volumes.placements_lit;
    }
    volumes.static_entry_placements.clear();
    for (std::size_t p = 0; p < scene.instances.size(); ++p)
        if (const u64 entry = static_entry(volumes, scene, p); entry != 0) volumes.static_entry_placements[entry].push_back(static_cast<u32>(p));
    for (const auto& [entry, placements] : volumes.static_entry_placements) bind_static_entry(volumes, scene, placements);
}

bool rebind_volume_placement(VolumeScene& volumes, const SceneData& scene, std::size_t placement) noexcept {
    if (!volumes.active() || placement >= volumes.placement_volume.size()) return false;
    // An entry's sphere spans all its instances, so a move re-picks the whole entry's volume.
    if (const u64 entry = static_entry(volumes, scene, placement); entry != 0) {
        const auto placements = volumes.static_entry_placements.find(entry);
        if (placements != volumes.static_entry_placements.end()) return bind_static_entry(volumes, scene, placements->second);
    }
    const u32 picked = volume_of(volumes, scene, placement);
    u32&      bound = volumes.placement_volume[placement];
    if (picked == bound) return false;
    if (bound < kMaxPreviewVolumes) --volumes.placements_lit;
    if (picked < kMaxPreviewVolumes) ++volumes.placements_lit;
    bound = picked;
    return true;
}

}  // namespace echo::render
