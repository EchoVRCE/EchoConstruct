#include <echo/renderer/lightmap_scene.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <utility>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/renderer/baked_lighting.hpp>

namespace echo::render {
namespace {

// The engine string hash (foundation's rad_hash) started from a seed instead of ~0: the same
// table and fold, so rad_hash(s) == seeded(~0, s). [LIGHTMAP_KEY.md §1]
const std::array<u64, 256>& rad_table() {
    static const std::array<u64, 256> table = [] {
        std::array<u64, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u64 result = 0;
            for (int bit = 7; bit >= 0; --bit) {
                if ((i >> bit) & 1u) result ^= 0x95AC9329AC4BC9B5ull;
                result <<= 1;
            }
            t[i] = result;
        }
        return t;
    }();
    return table;
}

u64 rad_hash_seeded(u64 seed, const char* s) noexcept {
    const std::array<u64, 256>& table = rad_table();
    u64 h = seed;
    for (; *s != '\0'; ++s) {
        auto c = static_cast<u64>(static_cast<std::int64_t>(static_cast<signed char>(*s)));
        if (*s >= 'A' && *s <= 'Z') c += 0x20;
        h = (c ^ table[(h >> 56) & 0xFFu]) ^ (h << 8);
    }
    return h;
}

void refuse(LightmapScene& out, GiBlocker blocker, std::string why) {
    out.blocker = blocker;
    out.why = std::move(why);
    out.diagnostics.push_back({Severity::Info, "RND.GI.OFF", out.why, "baked GI", std::nullopt});
}

const model::Resource* opaque_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, std::string(type_name).c_str()));
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    }
    return nullptr;
}

}  // namespace

u64 lightmap_bake_id(u64 actor_nodeid, u32 mesh_row) noexcept {
    char name[24];
    std::snprintf(name, sizeof name, "mesh-%u", mesh_row);
    return rad_hash_seeded(actor_nodeid, name);
}

namespace {

bool document_look(const model::Document& doc, LookConstants& look, std::string& why) {
    for (const model::Resource& resource : doc.resources) {
        if (resource.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto* body = std::get_if<model::PostProcessBody>(&resource.body);
        return body != nullptr && decode_look_constants(body->raw, look, why);
    }
    return false;
}

}  // namespace

bool document_world_ambient(const model::Document& doc, LinearRgb& out, std::string& why) {
    LookConstants look;
    if (!document_look(doc, look, why)) {
        why = "the level carries no decodable post-process settings, so k_world_ambient is unknown";
        return false;
    }
    out = look.ambient.world_ambient();
    return true;
}

bool document_lightmap_tables(const model::Document& doc, std::vector<u8>& table, std::vector<u8>& pool) {
    const model::Resource* si = opaque_named(doc, codecs::static_instance_emitter().type_name);
    const model::Resource* uv = opaque_named(doc, codecs::lightmap_uv_emitter().type_name);
    const auto* si_body = si ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    const auto* uv_body = uv ? std::get_if<model::OpaqueBody>(&uv->body) : nullptr;
    if (si_body == nullptr || uv_body == nullptr) return false;
    Result<std::vector<u8>> table_bytes = codecs::static_instance_model_from_body(*si_body);
    Result<std::vector<u8>> pool_bytes = codecs::lightmap_uv_model_from_body(*uv_body);
    if (!table_bytes.has_value() || !pool_bytes.has_value()) return false;
    table = std::move(table_bytes.value());
    pool = std::move(pool_bytes.value());
    return true;
}

bool read_lightmap_tables(LightmapScene& out, const model::Document& doc, const std::vector<u8>& table,
                          std::vector<u8> pool, std::string& why) {
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(table);
    if (!decoded.ok()) {
        why = "the static-instance table did not decode";
        return false;
    }
    if (pool.size() != decoded.value().lightmap_uv_bytes || pool.size() % 4 != 0) {
        why = "the LIGHTUV pool's size disagrees with the static-instance table";
        return false;
    }
    LightmapBinding& binding = out.binding;
    binding.table = std::move(decoded.value());
    binding.row_of_actor.clear();
    binding.span_of_bake.clear();
    binding.row_of_actor.reserve(binding.table.instances.size());
    for (u32 row = 0; row < binding.table.instances.size(); ++row) binding.row_of_actor.emplace(binding.table.instances[row].actor, row);
    binding.span_of_bake.reserve(binding.table.meshes.size());
    for (const codecs::StaticInstanceMesh& m : binding.table.meshes) {
        binding.span_of_bake.emplace(m.bake_id, LightmapSpan{m.first_lightmap_vertex, m.lightmap_vertex_count});
    }
    binding.page_of_model.clear();
    for (const codecs::StaticInstanceAsset& a : binding.table.assets) binding.page_of_model.emplace(a.model, a.lightmap_page);
    binding.lit_as = codecs::lightmap_row_sources(doc, binding.table);
    // A bake's table carries the words the export wrote; the stock words stay the Document's.
    std::vector<u8> own_table, own_pool;
    Result<codecs::StaticInstanceResource> own = document_lightmap_tables(doc, own_table, own_pool)
                                                     ? codecs::decode_static_instance_resource(own_table)
                                                     : Result<codecs::StaticInstanceResource>(std::vector<Diagnostic>{});
    binding.stock_probe = codecs::stock_probe_words(doc, own.has_value() ? own.value() : binding.table);
    out.level_pool.resize(pool.size() / 4);
    std::memcpy(out.level_pool.data(), pool.data(), pool.size());
    append_layer_pools(out);
    return true;
}

bool read_baked_lightmap_tables(LightmapScene& out, const model::Document& doc, LightmapProvider& baked, std::string& why) {
    std::vector<u8> table;
    std::vector<u8> pool;
    if (!baked.fetch_bound_tables(doc, table, pool)) {
        why = "no bake is bound";
        return false;
    }
    if (table.empty() && !(why = baked.bound_tables_refusal()).empty()) return false;
    if (!read_lightmap_tables(out, doc, table, std::move(pool), why)) return false;
    out.binding.lit_as.clear();
    return true;
}

namespace {
// ECHO_LIGHTMAP_MUTANT=probe-lit-skips-row: the e459b40e regression (a probe-lit placement resolves no row of its own),
// for the must-fail rows of the tests that cover it.
bool lightmap_mutant_is(const char* name) {
    char*       value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, "ECHO_LIGHTMAP_MUTANT") != 0 || !value) return false;
    const bool on = std::strcmp(value, name) == 0;
    std::free(value);
    return on;
}
bool probe_lit_skips_row_mutant() {
    static const bool planted = lightmap_mutant_is("probe-lit-skips-row");
    return planted;
}
// ECHO_LIGHTMAP_MUTANT=derived-drops-root-page: a derived model reads no page until its own row is baked (UNIQUEBAKE).
bool derived_drops_root_page_mutant() {
    static const bool planted = lightmap_mutant_is("derived-drops-root-page");
    return planted;
}
}  // namespace

u32 placement_lpidx(const codecs::StaticInstance* row, u32 light_mask) noexcept {
    const u32 probe = row != nullptr ? row->asset_word & 0xFFu : 0u;
    // A placement with no row yet (an import the export has not baked) gets one whose dl opens every slot
    // (placement_stage: a fresh row takes the sun's bit), so the preview shows it lit as the export will.
    const u32 dl = row != nullptr ? row->flag & 0xFFu : 0x7Fu;
    return probe | (dl << 8) | (light_mask << 16);
}

void bind_lightmap_placements(LightmapScene& out, const SceneData& scene, const MeshScene& mesh, const PlacementLayer& layer_of) {
    static const LightmapBinding kNoBinding;
    out.placement_rows.assign(scene.instances.size() * kLightmapPlacementWords, 0);
    out.placement_stock_probe.assign(scene.instances.size(), codecs::StockProbeWord{});
    out.row_records.clear();
    out.lit_unbound_placements.clear();
    out.placement_baked.assign(scene.instances.size(), 0);
    out.placements_baked = out.placements_unbaked = out.placements_off_page = out.placements_lit_unbound = 0;
    out.placements_instance_model = out.placements_not_mesh = out.placements_no_drawn_row = out.placements_no_actor = 0;
    out.rows_resolved = out.rows_missing = out.rows_count_mismatch = out.rows_unaddressable = 0;

    // Per model: the vertex count of every drawn mesh row, indexed by the row.
    std::unordered_map<u64, std::vector<u32>> rows_of_model;
    std::unordered_map<u64, u64>              root_of_model;
    for (const MeshBatch& batch : mesh.batches) {
        if (batch.root_model != 0) root_of_model.emplace(batch.model_asset, batch.root_model);
        if (batch.mesh_row == MeshBatch::kNoMeshRow) continue;
        std::vector<u32>& rows = rows_of_model[batch.model_asset];
        if (rows.size() <= batch.mesh_row) rows.resize(batch.mesh_row + 1, 0);
        rows[batch.mesh_row] = batch.row_vertices;
    }

    for (std::size_t p = 0; p < scene.instances.size(); ++p) {
        const GpuInstance& inst = scene.instances[p];
        if (inst.klass >= scene.classes.size()) continue;
        const u32 light_mask = p < scene.placement_light_mask.size() ? scene.placement_light_mask[p] : SceneData::kAllLightMask;
        // A dynamic placement has no static row; the volume-lit PS reads only its light mask (BK14.md).
        // A CModelCR's is the scene constructor's constant; a CInstanceModelCR row carries its own.
        if (scene.classes[inst.klass].kind == ClassKind::DynamicMeshAsset) {
            out.placement_rows[p * kLightmapPlacementWords + 2] = kDynamicLpidx;
            continue;
        }
        if ((inst.flags & (kInstanceModelRow | kUnscriptedInstanceModelRow)) != 0) {
            out.placement_rows[p * kLightmapPlacementWords + 2] = light_mask << 16;
            ++out.placements_instance_model;
            continue;
        }
        if ((inst.flags & kProbeLitRow) != 0 && probe_lit_skips_row_mutant()) {
            out.placement_rows[p * kLightmapPlacementWords + 2] = u32{scene.probe_lit_light_mask} << 16;
            continue;
        }
        if (scene.classes[inst.klass].kind != ClassKind::MeshAsset) {
            ++out.placements_not_mesh;
            continue;
        }
        const auto rows = rows_of_model.find(scene.classes[inst.klass].key);
        if (rows == rows_of_model.end()) {
            ++out.placements_no_drawn_row;
            continue;
        }
        const u32 actor_index = p < scene.placement_actor.size() ? scene.placement_actor[p] : SceneData::kNoActor;
        if (actor_index >= scene.actor_nodeids.size()) {
            ++out.placements_no_actor;
            continue;
        }
        const u32 layer = layer_of ? layer_of(static_cast<u32>(p)) : kNoLayer;
        const LayerGi* layer_gi = nullptr;
        for (const LayerGi& g : out.layer_gi) {
            if (g.layer == layer) layer_gi = &g;
        }
        // A layer's nodeids are its own level's: the open level's table never keys them.
        const LightmapBinding&               binding = layer_gi != nullptr ? layer_gi->binding : layer == kNoLayer ? out.binding : kNoBinding;
        const std::vector<LightmapPageSets>& pages = layer_gi != nullptr ? layer_gi->pages : out.pages;
        const u32                            uv_base = layer_gi != nullptr ? layer_gi->uv_base : 0u;
        const u64  placed = scene.actor_nodeids[actor_index];
        const auto lit_as = binding.lit_as.find(placed);
        const u64  actor = lit_as != binding.lit_as.end() ? lit_as->second : placed;
        const auto found = binding.row_of_actor.find(actor);
        const codecs::StaticInstance* row_data = found != binding.row_of_actor.end() ? &binding.table.instances[found->second] : nullptr;
        const bool has_rows = binding.span_of_bake.count(lightmap_bake_id(actor, 0)) != 0;
        out.placement_rows[p * kLightmapPlacementWords + 2] = placement_lpidx(row_data, light_mask);
        if (const auto stock = binding.stock_probe.find(placed); stock != binding.stock_probe.end()) out.placement_stock_probe[p] = stock->second;
        const LightmapPageSets* page = nullptr;
        // A derived model (make unique, split) reads its root's page until a bake gives it a row of its own; its
        // rows still have to match the bake's spans, so a copy whose geometry changed stays unbaked and is listed.
        const u64 model = scene.classes[inst.klass].key;
        auto      model_page = binding.page_of_model.find(model);
        if (const auto root = root_of_model.find(model);
            model_page == binding.page_of_model.end() && root != root_of_model.end() && !derived_drops_root_page_mutant()) {
            model_page = binding.page_of_model.find(root->second);
        }
        if (model_page != binding.page_of_model.end()) {
            for (const LightmapPageSets& candidate : pages) {
                if (candidate.page == model_page->second) page = &candidate;
            }
        }
        if (row_data == nullptr || row_data->word8 == codecs::kNoLightmap || page == nullptr || row_data->word8 >= page->sets) {
            if (row_data != nullptr && row_data->word8 != codecs::kNoLightmap && page == nullptr) ++out.placements_off_page;
            ++out.placements_unbaked;
            if (has_rows) {
                ++out.placements_lit_unbound;
                out.lit_unbound_placements.push_back(static_cast<u32>(p));
            }
            continue;
        }
        const u32 set = page->first_set + row_data->word8;
        const u32 five = page->slices_per_set == 5 ? kLightmapFiveSlices : 0u;
        const u32 base = static_cast<u32>(out.row_records.size());
        u32       resolved = 0;
        for (u32 row = 0; row < rows->second.size(); ++row) {
            u32 record = kLightmapNone;
            const bool drawn = rows->second[row] != 0;
            const auto span = drawn ? binding.span_of_bake.find(lightmap_bake_id(actor, row)) : binding.span_of_bake.end();
            if (!drawn) {
                // a row outside the near tier: never drawn, so never looked up
            } else if (span == binding.span_of_bake.end()) {
                ++out.rows_missing;
            } else if (span->second.count != rows->second[row]) {
                ++out.rows_count_mismatch;
            } else if (const u64 first = u64{uv_base} + span->second.first;
                       set > kLightmapSetMax || first > kLightmapFirstMask || first + span->second.count > out.uv_pool.size()) {
                ++out.rows_unaddressable;
            } else {
                record = (set << kLightmapSetShift) | five | static_cast<u32>(first);
                ++out.rows_resolved;
                ++resolved;
            }
            out.row_records.push_back(record);
        }
        out.placement_rows[p * kLightmapPlacementWords] = base;
        out.placement_rows[p * kLightmapPlacementWords + 1] = static_cast<u32>(rows->second.size());
        if (resolved > 0) {
            ++out.placements_baked;
            out.placement_baked[p] = 1;
        } else {
            ++out.placements_unbaked;
            if (has_rows) {
                ++out.placements_lit_unbound;
                out.lit_unbound_placements.push_back(static_cast<u32>(p));
            }
        }
    }
    // Probe-lit is a draw-time choice: the placement's own rows still resolve above, so a bake that covers it binds
    // (and the editor then clears the flag) even when it is the level's only static.
    for (std::size_t p = 0; p < scene.instances.size(); ++p) {
        if ((scene.instances[p].flags & kProbeLitRow) == 0) continue;
        u32* words = &out.placement_rows[p * kLightmapPlacementWords];
        words[0] = 0;
        words[1] = 0;
        words[2] = u32{scene.probe_lit_light_mask} << 16;
        out.placement_stock_probe[p] = codecs::StockProbeWord{};
    }
}

namespace {

// False with a non-empty `why`: a texture the provider lacks fails before any decoder could say why.
bool load_page_texture(LightmapProvider& provider, u64 name, codecs::TextureReader& reader, std::string& why) {
    TextureBlobs blobs;
    char         hex[24];
    std::snprintf(hex, sizeof hex, "0x%016llX", static_cast<unsigned long long>(name));
    if (!provider.fetch_texture(static_cast<Symbol64>(name), blobs)) {
        why = std::string("neither the bake nor the level holds both files of texture ") + hex;
        return false;
    }
    why.clear();
    if (reader.decode(blobs.resource, blobs.sidecar, why)) return true;
    if (why.empty()) why = std::string("texture ") + hex + " did not decode";
    return false;
}

// Level 0 of every slice, slice-major. False with `error` when the texture does not load or lacks a slice.
bool load_occlusion_map(LightmapProvider& provider, u64 texture, OcclusionMap& out, std::string& error) {
    codecs::TextureReader reader;
    if (!load_page_texture(provider, texture, reader, error)) return false;
    const codecs::TextureResource& t = reader.resource();
    const u64 slice_bytes = codecs::dxgi_image_bytes(t.dxgi_format, t.full_width, t.full_height);
    std::vector<u8> texels(static_cast<std::size_t>(slice_bytes * t.array_size));
    u32 found = 0;
    for (std::size_t i = 0; i < t.images.size(); ++i) {
        const codecs::TextureImage& image = t.images[i];
        if (image.level != 0 || image.slice >= t.array_size || image.bytes != slice_bytes) continue;
        std::memcpy(texels.data() + image.slice * slice_bytes, reader.resource().image_data(i), static_cast<std::size_t>(slice_bytes));
        ++found;
    }
    if (found != t.array_size) {
        error = "the payload does not hold every slice at full size";
        return false;
    }
    out = {t.dxgi_format, t.full_width, t.full_height, t.array_size, std::move(texels)};
    return true;
}

// D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION
constexpr u32 kMaxTextureArraySlices = 2048;

// The slot's maps of every GI page as one array: page n's first `sets` slices at its `first_set`. A
// single page keeps its map whole.
bool load_occlusion_pages(LightmapProvider& provider, const std::vector<const LightMapPage*>& pages,
                          const std::vector<LightmapPageSets>& sets, LightMapSlot slot, u32 total_sets, OcclusionMap& out,
                          std::string& error) {
    for (std::size_t n = 0; n < pages.size(); ++n) {
        OcclusionMap map;
        if (!load_occlusion_map(provider, pages[n]->texture(slot), map, error)) return false;
        if (map.slices < sets[n].sets) {
            error = "lightmap page " + std::to_string(sets[n].page) + " holds fewer slices than it has sets";
            return false;
        }
        if (pages.size() == 1) {
            out = std::move(map);
            return true;
        }
        const std::size_t slice_bytes = map.texels.size() / map.slices;
        if (n == 0) {
            out = {map.format, map.width, map.height, total_sets, std::vector<u8>(slice_bytes * total_sets)};
        } else if (map.format != out.format || map.width != out.width || map.height != out.height) {
            error = "lightmap pages " + std::to_string(sets.front().page) + " and " + std::to_string(sets[n].page)
                    + " differ in its size or format";
            return false;
        }
        std::memcpy(out.texels.data() + sets[n].first_set * slice_bytes, map.texels.data(), sets[n].sets * slice_bytes);
    }
    return true;
}

// The lightmap half: GI, occlusion, the row tables. A refusal stops here and leaves the scene's volumes
// and probes to build_lightmap_scene.
// ECHO_LIGHTMAP_MUTANT=gi-only-page-refused: a page with a GI texture and no ao0 is not taken, as before Quest's
// one-slice pages were read, for the must-fail of the checks that draw them.
static bool gi_only_page_refused_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_LIGHTMAP_MUTANT") != 0 || !value) return false;
        const bool on = std::strcmp(value, "gi-only-page-refused") == 0;
        std::free(value);
        return on;
    }();
    return planted;
}

// The provider's GI-carrying pages: their texels and occlusion maps. False, refused, when they do not load.
// A page that ships GI without ao0 (Quest's) holds one non-directional slice per set.
bool load_gi_pages(LightmapScene& out, LightmapProvider& provider) {
    std::vector<u8> bytes;
    LightMapData    maps;
    std::string     error;
    if (!provider.fetch_light_maps(bytes) || !decode_light_map_resource(bytes, maps, error)) {
        refuse(out, GiBlocker::NoGiPage, "the level has no readable CGLightMapResource" + (error.empty() ? "" : ": " + error));
        return false;
    }
    // Every page that carries GI, each with its own k; the engine picks one per model (bind_lightmap_placements).
    std::vector<u32> gi_page_indices;
    for (u32 i = 0; i < maps.pages.size(); ++i) {
        const LightMapPage& p = maps.pages[i];
        if (p.wants_engine_default(LightMapSlot::Gi)) continue;
        if (gi_only_page_refused_mutant() && p.wants_engine_default(LightMapSlot::Ao0)) continue;
        gi_page_indices.push_back(i);
    }
    if (gi_page_indices.empty()) {
        refuse(out, GiBlocker::NoGiPage, "no lightmap page carries a GI texture");
        return false;
    }
    std::vector<codecs::TextureReader> gi_readers(gi_page_indices.size());
    std::vector<const LightMapPage*>   gi_pages;
    out.pages.clear();
    u32 gi_end = 0;
    u32 set_end = 0;
    for (std::size_t n = 0; n < gi_page_indices.size(); ++n) {
        const LightMapPage&   page = maps.pages[gi_page_indices[n]];
        const std::string     which = "lightmap page " + std::to_string(gi_page_indices[n]);
        codecs::TextureReader ao_reader;
        const bool            directional = !page.wants_engine_default(LightMapSlot::Ao0);
        if (!load_page_texture(provider, page.texture(LightMapSlot::Gi), gi_readers[n], error)) {
            refuse(out, GiBlocker::NoGiPage, "the GI texture of " + which + " did not load: " + error);
            return false;
        }
        if (directional && !load_page_texture(provider, page.texture(LightMapSlot::Ao0), ao_reader, error)) {
            refuse(out, GiBlocker::NoGiPage, "the ao0 texture of " + which + " did not load: " + error);
            return false;
        }
        const codecs::TextureResource& gi = gi_readers[n].resource();
        const LightMapTextureShape shape{gi.full_width, gi.full_height, gi.total_mips, gi.array_size, gi.dxgi_format, gi.is_srgb};
        if (!gi_texture_is_linear_hdr(shape)) {
            refuse(out, GiBlocker::AtlasNotLinearHdr, "the GI texture of " + which + " is not a one-mip linear BC6H_UF16 array");
            return false;
        }
        const codecs::TextureResource& first = gi_readers.front().resource();
        if (gi.dxgi_format != first.dxgi_format || gi.full_width != first.full_width || gi.full_height != first.full_height) {
            refuse(out, GiBlocker::AtlasNotLinearHdr,
                   "the GI textures of lightmap pages " + std::to_string(gi_page_indices.front()) + " and "
                       + std::to_string(gi_page_indices[n]) + " differ in size or format, so one texture array cannot hold both");
            return false;
        }
        const u32 k = directional ? slices_per_lightmap_set(gi.array_size, ao_reader.resource().array_size) : kGiOnlySlicesPerSet;
        if (gi_encoding(k) == GiEncoding::Unknown) {
            refuse(out, GiBlocker::EncodingUnknown, "the GI/AO array sizes of " + which + " do not divide into lightmap sets");
            return false;
        }
        // The vertex shader takes a row's k from its five-slice bit, else from the scene's first page.
        if (n > 0 && (k == kGiOnlySlicesPerSet) != (out.pages.front().slices_per_set == kGiOnlySlicesPerSet)) {
            refuse(out, GiBlocker::EncodingUnknown,
                   "lightmap pages " + std::to_string(gi_page_indices.front()) + " and " + std::to_string(gi_page_indices[n])
                       + " mix one-slice and directional GI, which one draw cannot read together");
            return false;
        }
        const u32 first_set = std::max(set_end, (gi_end + k - 1) / k);
        out.pages.push_back({gi_page_indices[n], first_set, gi.array_size / k, k});
        gi_pages.push_back(&page);
        gi_end = k * first_set + gi.array_size;
        set_end = first_set + gi.array_size / k;
    }
    if (gi_end > kMaxTextureArraySlices) {
        refuse(out, GiBlocker::NoGiPage,
               std::to_string(out.pages.size()) + " lightmap pages need " + std::to_string(gi_end)
                   + " GI slices, more than one Direct3D 12 texture array holds (2048)");
        return false;
    }
    out.slices_per_set = out.pages.front().slices_per_set;
    out.encoding = gi_encoding(out.slices_per_set);
    out.gi_page = out.pages.front().page;

    const codecs::TextureResource& first_gi = gi_readers.front().resource();
    out.gi_format = first_gi.dxgi_format;
    out.gi_width = first_gi.full_width;
    out.gi_height = first_gi.full_height;
    out.gi_slices = gi_end;
    out.level_atlas_height = out.gi_height;
    const u64 slice_bytes = codecs::dxgi_image_bytes(first_gi.dxgi_format, first_gi.full_width, first_gi.full_height);
    out.gi_texels.assign(static_cast<std::size_t>(slice_bytes * gi_end), 0);
    for (std::size_t n = 0; n < gi_readers.size(); ++n) {
        const codecs::TextureResource& gi = gi_readers[n].resource();
        const u64 base = u64{out.pages[n].slices_per_set} * out.pages[n].first_set;
        u32 slices_found = 0;
        for (std::size_t i = 0; i < gi.images.size(); ++i) {
            const codecs::TextureImage& image = gi.images[i];
            if (image.level != 0 || image.slice >= gi.array_size || image.bytes != slice_bytes) continue;
            std::memcpy(out.gi_texels.data() + (base + image.slice) * slice_bytes, gi.image_data(i), static_cast<std::size_t>(slice_bytes));
            ++slices_found;
        }
        if (slices_found != gi.array_size) {
            out.gi_texels.clear();
            refuse(out, GiBlocker::NoGiPage,
                   "the GI payload of lightmap page " + std::to_string(out.pages[n].page) + " does not hold every slice at full size");
            return false;
        }
    }
    out.sets = set_end;

    struct OcclusionSlot {
        LightMapSlot  slot;
        OcclusionMap* map;
        const char*   name;
        const char*   fallback;
    };
    const OcclusionSlot occlusion[] = {
        {LightMapSlot::DirLightOcclusion, &out.dir_occ, "DirOcc", "the runtime lights it masks draw unmasked"},
        {LightMapSlot::PunctualOcclusion, &out.pun_occ, "PunOcc", "the runtime lights it masks draw unmasked"},
        {LightMapSlot::Ao0, &out.ao0, "ao0", "the ambient specular draws unoccluded"},
        {LightMapSlot::Ao1, &out.ao1, "ao1", "the ambient specular draws unoccluded"},
    };
    for (const OcclusionSlot& o : occlusion) {
        const auto shipped = std::count_if(gi_pages.begin(), gi_pages.end(), [&](const LightMapPage* p) { return !p->wants_engine_default(o.slot); });
        if (shipped == 0) continue;
        if (static_cast<std::size_t>(shipped) != gi_pages.size()) {
            error = "only some lightmap pages ship it";
        } else if (load_occlusion_pages(provider, gi_pages, out.pages, o.slot, out.sets, *o.map, error)) {
            continue;
        }
        *o.map = {};
        out.diagnostics.push_back({Severity::Warning, "RND.GI.OCCLUSION",
                                   std::string(o.name) + " did not load (" + error + "); " + o.fallback, "baked GI",
                                   std::nullopt});
    }

    return true;
}

void build_baked_gi(LightmapScene& out, const model::Document& doc, const SceneData& scene, const MeshScene& mesh,
                    LightmapProvider& provider) {
    std::string   ambient_why;
    if (LookConstants look; document_look(doc, look, ambient_why)) out.exposure = look.exposure;
    if (!document_world_ambient(doc, out.world_ambient, ambient_why)) {
        refuse(out, GiBlocker::NoGiPage, ambient_why);
        return;
    }
    out.ambient_read = true;
    if (LookConstants look; document_look(doc, look, ambient_why)) out.fog_density = look.fog.shader_density();
    if (!load_gi_pages(out, provider)) return;

    std::vector<u8> bytes;
    std::string     error;
    // A bound bake's tables, else the Document's (an add appends rows to them); they are what the export ships.
    std::vector<u8> pool;
    if (provider.fetch_bound_tables(doc, bytes, pool)) {
        const std::string refusal = bytes.empty() ? provider.bound_tables_refusal() : std::string{};
        if (!refusal.empty()) error = refusal;
        if (!refusal.empty() || !read_lightmap_tables(out, doc, bytes, std::move(pool), error)) {
            refuse(out, GiBlocker::NoLightmapUvPool, "the bake's lightmap tables: " + error);
            return;
        }
        out.binding.lit_as.clear();
    } else {
        if (!document_lightmap_tables(doc, bytes, pool)
            && !(provider.fetch_static_instances(bytes) && provider.fetch_light_uv_pool(pool))) {
            refuse(out, GiBlocker::NoLightmapUvPool, "the level has no static-instance table or LIGHTUV pool");
            return;
        }
        if (!read_lightmap_tables(out, doc, bytes, std::move(pool), error)) {
            refuse(out, GiBlocker::NoLightmapUvPool, error);
            return;
        }
    }
    bind_lightmap_placements(out, scene, mesh);
    settle_baked_gi(out);
}

}  // namespace

void settle_baked_gi(LightmapScene& out) {
    if (out.row_records.empty()) {
        refuse(out, GiBlocker::SetIndexUnresolved, "no drawn placement resolved a lightmap row");
        return;
    }
    if (out.rows_unaddressable > 0) {
        out.diagnostics.push_back({Severity::Warning, "RND.GI.UNADDRESSABLE",
                                   std::to_string(out.rows_unaddressable)
                                       + " lightmap rows name a set above 255 or a UV past 2^23 and draw unlit",
                                   "baked GI", std::nullopt});
    }
    out.blocker = GiBlocker::None;
    out.diagnostics.push_back({Severity::Info, "RND.GI.ON",
                               std::to_string(out.placements_baked) + " placements lit from " + std::to_string(out.rows_resolved)
                                   + " lightmap rows; " + std::to_string(out.placements_unbaked) + " carry no bake; "
                                   + std::to_string(out.rows_missing + out.rows_count_mismatch + out.rows_unaddressable)
                                   + " rows refused",
                               "baked GI", std::nullopt});
}

LightmapScene build_layer_lightmaps(const model::Document& layer_doc, LightmapProvider& provider) {
    LightmapScene out;
    if (!load_gi_pages(out, provider)) return out;
    std::vector<u8> table;
    std::vector<u8> pool;
    std::string     error;
    if (!document_lightmap_tables(layer_doc, table, pool)
        && !(provider.fetch_static_instances(table) && provider.fetch_light_uv_pool(pool))) {
        refuse(out, GiBlocker::NoLightmapUvPool, "the layer has no static-instance table or LIGHTUV pool");
        return out;
    }
    if (!read_lightmap_tables(out, layer_doc, table, std::move(pool), error)) {
        refuse(out, GiBlocker::NoLightmapUvPool, error);
        return out;
    }
    out.blocker = GiBlocker::None;
    return out;
}

namespace {

// Copies `slices` slices of `height` rows from `from` to `to` at `new_height` rows each, repeating each slice's last row
// of blocks: the padding lies outside every chart, and the repeat keeps a filtered tap at the atlas's edge on its texels.
// False, leaving `to` as it was, when `from` is shorter than the slices it should hold.
bool copy_padded(u8* to, std::span<const u8> from, u64 first_slice, u32 format, u32 width, u32 height, u32 new_height, u64 slices) {
    const u64 from_bytes = codecs::dxgi_image_bytes(format, width, height);
    const u64 to_bytes = codecs::dxgi_image_bytes(format, width, new_height);
    const u64 row_bytes = codecs::dxgi_image_bytes(format, width, 4);
    if (from.size() < (first_slice + slices) * from_bytes || from_bytes < row_bytes) return false;
    for (u64 s = 0; s < slices; ++s) {
        const u8* src = from.data() + (first_slice + s) * from_bytes;
        u8*       dst = to + s * to_bytes;
        std::memcpy(dst, src, static_cast<std::size_t>(from_bytes));
        for (u64 at = from_bytes; at + row_bytes <= to_bytes; at += row_bytes)
            std::memcpy(dst + at, src + from_bytes - row_bytes, static_cast<std::size_t>(row_bytes));
    }
    return true;
}

void append_scaled(std::vector<u32>& pool, const std::vector<u32>& from, u32 atlas_height, u32 array_height) {
    if (atlas_height == 0 || atlas_height == array_height) {
        pool.insert(pool.end(), from.begin(), from.end());
        return;
    }
    const double scale = static_cast<double>(atlas_height) / array_height;
    for (const u32 uv : from) {
        const u32 v = static_cast<u32>(std::lround((uv >> 16) * scale));
        pool.push_back((uv & 0xFFFFu) | (v << 16));
    }
}

constexpr OcclusionMap LightmapScene::*kOcclusionMaps[] = {&LightmapScene::dir_occ, &LightmapScene::pun_occ, &LightmapScene::ao0,
                                                           &LightmapScene::ao1};

}  // namespace

// Two passes: the first places every layer and settles the arrays' size and which occlusion maps survive, the second
// copies each texel once into the final arrays.
LightmapScene merge_layer_lightmaps(const LightmapScene& level, std::span<const LayerLightmaps> layers) {
    LightmapScene out;
    out.blocker = level.blocker;
    out.why = level.why;
    out.encoding = level.encoding;
    out.slices_per_set = level.slices_per_set;
    out.sets = level.sets;
    out.gi_page = level.gi_page;
    out.pages = level.pages;
    out.gi_format = level.gi_format;
    out.gi_width = level.gi_width;
    out.gi_height = level.gi_height;
    out.gi_slices = level.gi_slices;
    out.level_atlas_height = level.level_atlas_height;
    bool occlusion_kept[std::size(kOcclusionMaps)];
    for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
        const OcclusionMap& from = level.*kOcclusionMaps[m];
        out.*kOcclusionMaps[m] = {from.format, from.width, from.height, from.slices, {}};
        occlusion_kept[m] = from.bound();
    }
    bool copy_level = !level.gi_texels.empty();
    bool have_gi = copy_level;
    std::vector<const LightmapScene*> merged;

    for (const LayerLightmaps& source : layers) {
        const LightmapScene& layer = *source.gi;
        const auto skip = [&](const std::string& why) {
            out.diagnostics.push_back({Severity::Warning, "RND.GI.LAYER",
                                       "layer " + std::to_string(source.layer) + " draws without its baked lighting: " + why,
                                       "baked GI", std::nullopt});
        };
        if (!layer.active() || layer.gi_texels.empty()) {
            skip(layer.why.empty() ? "it ships none" : layer.why);
            continue;
        }
        const bool first = !have_gi;
        if (first) {
            copy_level = false;
            out.pages.clear();
            out.sets = out.gi_slices = 0;
            out.gi_format = layer.gi_format;
            out.gi_width = layer.gi_width;
            out.gi_height = layer.gi_height;
            out.slices_per_set = layer.slices_per_set;
            out.encoding = layer.encoding;
            out.gi_page = layer.gi_page;
            for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
                const OcclusionMap& from = layer.*kOcclusionMaps[m];
                occlusion_kept[m] = from.bound();
                out.*kOcclusionMaps[m] = occlusion_kept[m] ? OcclusionMap{from.format, layer.gi_width, layer.gi_height, 0, {}} : OcclusionMap{};
            }
        } else if (layer.gi_format != out.gi_format || layer.gi_width != out.gi_width) {
            skip("its GI atlas differs in width or format from the open level's, so one texture array cannot hold both");
            continue;
        } else if ((layer.slices_per_set == kGiOnlySlicesPerSet) != (out.slices_per_set == kGiOnlySlicesPerSet)) {
            skip("one of its GI and the open level's is one-slice and the other directional, which one draw cannot read together");
            continue;
        } else {
            for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
                const OcclusionMap& map = out.*kOcclusionMaps[m];
                if (occlusion_kept[m] && (map.width != out.gi_width || map.height != out.gi_height)) {
                    skip("the open level's occlusion maps are not at its GI's size, so they cannot be padded with it; they are dropped");
                    occlusion_kept[m] = false;
                    out.*kOcclusionMaps[m] = OcclusionMap{};
                }
            }
        }
        // Placed as build_baked_gi places a level's pages: a page's GI starts at slice k * first_set.
        std::vector<LightmapPageSets> pages;
        u32 gi_end = out.gi_slices;
        u32 set_end = out.sets;
        for (const LightmapPageSets& p : layer.pages) {
            const u32 k = p.slices_per_set;
            const u32 first_set = std::max(set_end, (gi_end + k - 1) / k);
            pages.push_back({p.page, first_set, p.sets, k});
            gi_end = k * (first_set + p.sets);
            set_end = first_set + p.sets;
        }
        if (gi_end > kMaxTextureArraySlices) {
            skip("the open level's and its GI need " + std::to_string(gi_end) + " slices, more than one texture array holds (2048)");
            continue;
        }
        const u32 height = std::max(out.gi_height, layer.gi_height);
        out.gi_height = height;
        // An occlusion map is one slice per set at the GI's size: it survives only while every page in the array ships it alike.
        for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
            OcclusionMap&       to = out.*kOcclusionMaps[m];
            const OcclusionMap& from = layer.*kOcclusionMaps[m];
            if (!occlusion_kept[m]) continue;
            to.height = height;
            if (!from.bound() || from.format != to.format || from.width != layer.gi_width || from.height != layer.gi_height) {
                if (!first) skip("an occlusion map it does not ship alike; the open level's is dropped as well");
                occlusion_kept[m] = false;
                to = OcclusionMap{};
                continue;
            }
            to.slices = set_end;
        }
        have_gi = true;
        out.gi_slices = gi_end;
        out.sets = set_end;
        out.layer_gi.push_back({source.layer, layer.binding, std::move(pages), layer.level_pool, 0, layer.gi_height});
        merged.push_back(&layer);
    }
    if (merged.empty()) return out;

    const u32 height = out.gi_height;
    const u64 slice_bytes = codecs::dxgi_image_bytes(out.gi_format, out.gi_width, height);
    out.gi_texels.resize(static_cast<std::size_t>(slice_bytes * out.gi_slices), 0);
    if (copy_level) copy_padded(out.gi_texels.data(), level.gi_texels, 0, level.gi_format, level.gi_width, level.gi_height, height, level.gi_slices);
    for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
        OcclusionMap& to = out.*kOcclusionMaps[m];
        if (!occlusion_kept[m]) continue;
        to.texels.resize(static_cast<std::size_t>(codecs::dxgi_image_bytes(to.format, to.width, height) * to.slices), 0);
        const OcclusionMap& from = level.*kOcclusionMaps[m];
        if (copy_level) copy_padded(to.texels.data(), from.texels, 0, from.format, from.width, from.height, height, from.slices);
    }
    for (std::size_t n = 0; n < merged.size(); ++n) {
        const LightmapScene& layer = *merged[n];
        const LayerGi&       placed = out.layer_gi[n];
        for (std::size_t p = 0; p < placed.pages.size(); ++p) {
            const u64 k = placed.pages[p].slices_per_set;
            copy_padded(out.gi_texels.data() + k * placed.pages[p].first_set * slice_bytes, layer.gi_texels, k * layer.pages[p].first_set,
                        layer.gi_format, layer.gi_width, layer.gi_height, height, k * placed.pages[p].sets);
            for (std::size_t m = 0; m < std::size(kOcclusionMaps); ++m) {
                if (!occlusion_kept[m]) continue;
                OcclusionMap&       to = out.*kOcclusionMaps[m];
                const OcclusionMap& from = layer.*kOcclusionMaps[m];
                const u64           occ_bytes = codecs::dxgi_image_bytes(to.format, to.width, height);
                copy_padded(to.texels.data() + placed.pages[p].first_set * occ_bytes, from.texels, layer.pages[p].first_set, from.format,
                            from.width, from.height, height, placed.pages[p].sets);
            }
        }
    }
    return out;
}

void append_layer_pools(LightmapScene& out) {
    out.uv_pool.clear();
    append_scaled(out.uv_pool, out.level_pool, out.level_atlas_height, out.gi_height);
    for (LayerGi& g : out.layer_gi) {
        g.uv_base = static_cast<u32>(out.uv_pool.size());
        append_scaled(out.uv_pool, g.uv_pool, g.atlas_height, out.gi_height);
    }
}

LightmapScene take_gi_arrays(LightmapScene& from) {
    LightmapScene arrays;
    arrays.blocker = from.blocker;
    arrays.why = from.why;
    arrays.encoding = from.encoding;
    arrays.slices_per_set = from.slices_per_set;
    arrays.sets = from.sets;
    arrays.gi_page = from.gi_page;
    arrays.pages = from.pages;
    arrays.gi_format = from.gi_format;
    arrays.gi_width = from.gi_width;
    arrays.gi_height = from.gi_height;
    arrays.gi_slices = from.gi_slices;
    arrays.level_atlas_height = from.level_atlas_height;
    arrays.gi_texels = std::exchange(from.gi_texels, {});
    for (auto [to, map] : {std::pair{&arrays.dir_occ, &from.dir_occ}, std::pair{&arrays.pun_occ, &from.pun_occ},
                           std::pair{&arrays.ao0, &from.ao0}, std::pair{&arrays.ao1, &from.ao1}}) {
        *to = {map->format, map->width, map->height, map->slices, std::exchange(map->texels, {})};
    }
    return arrays;
}

void adopt_gi_arrays(LightmapScene& to, const LightmapScene& arrays) {
    to.encoding = arrays.encoding;
    to.slices_per_set = arrays.slices_per_set;
    to.sets = arrays.sets;
    to.gi_page = arrays.gi_page;
    to.gi_format = arrays.gi_format;
    to.gi_width = arrays.gi_width;
    to.gi_height = arrays.gi_height;
    to.gi_slices = arrays.gi_slices;
    to.gi_uploaded_fnv1a = arrays.gi_uploaded_fnv1a;
    for (auto [mine, theirs] : {std::pair{&to.dir_occ, &arrays.dir_occ}, std::pair{&to.pun_occ, &arrays.pun_occ},
                                std::pair{&to.ao0, &arrays.ao0}, std::pair{&to.ao1, &arrays.ao1}}) {
        *mine = {theirs->format, theirs->width, theirs->height, theirs->slices, {}};
    }
    to.layer_gi = arrays.layer_gi;
    append_layer_pools(to);
}

// The level's lighting inputs are independent, as in the engine: a level without a usable lightmap
// still binds its irradiance volumes (the pick reads the volume registry alone; the static
// shader's missing lightmap is the engine's gi_lightmap_default) and its reflection probes.
LightmapScene build_lightmap_scene(const model::Document& doc, const SceneData& scene, const MeshScene& mesh,
                                   LightmapProvider& provider) {
    LightmapScene out;
    build_baked_gi(out, doc, scene, mesh, provider);
    out.decals = build_decal_scene(doc, provider);
    if (out.decals.rows_unposed > 0) {
        out.diagnostics.push_back({Severity::Warning, "RND.DECAL.UNPOSED",
                                   std::to_string(out.decals.rows_unposed) + " of " + std::to_string(out.decals.rows.size())
                                       + " decal rows name an actor the Document does not hold and are not drawn",
                                   "decals", std::nullopt});
    }
    out.volumes = build_volume_scene(doc, scene, mesh, provider);
    std::vector<u8> probe_resource;
    std::vector<u8> probe_sidecar;
    if (provider.fetch_probe_resource(probe_resource) && provider.fetch_probe_sidecar(probe_sidecar)) {
        out.probes = build_probe_scene(probe_resource, std::move(probe_sidecar));
        std::string why;
        if (out.probes.active && !document_probe_look(doc, out.probes, why)) {
            out.probes = ProbeScene{};
            out.probes.why = why;
        }
        if (out.probes.active) bind_probe_placements(out.probes, scene, out.placement_stock_probe);
    } else {
        out.probes.why = "the level ships no reflection probe resource and sidecar";
    }
    return out;
}

SurfacePathCensus census_surface_paths(const MeshScene& mesh, const MaterialScene& materials, const LightmapScene& lightmaps,
                                       bool material_law, bool volume_lighting) {
    SurfacePathCensus census;
    const VolumeScene& volumes = lightmaps.volumes;
    const bool         has_laws = material_law && materials.batch_law.size() == mesh.batches.size();
    const bool         has_modes = materials.batch_mode.size() == mesh.batches.size();
    const std::size_t  placements = lightmaps.placement_rows.size() / kLightmapPlacementWords;
    for (std::size_t b = 0; b < mesh.batches.size(); ++b) {
        const MeshBatch& batch = mesh.batches[b];
        const u32        law_flags = has_laws ? materials.batch_law[b].flags : 0u;
        const bool       emits = (law_flags & codecs::kLawHasEmissive) != 0u;
        const bool       flat = !has_modes || materials.batch_mode[b] == ShadeMode::Flat;
        const std::size_t last = std::min<std::size_t>(batch.first_instance + batch.instance_count, mesh.instances.size());
        for (std::size_t k = batch.first_instance; k < last; ++k) {
            const u32  placement = mesh.instances[k].pad;
            const u32* run = placement < placements ? &lightmaps.placement_rows[placement * kLightmapPlacementWords] : nullptr;
            const u32  volume = placement < volumes.placement_volume.size() ? volumes.placement_volume[placement] : kNoVolume;
            SurfacePath path = SurfacePath::StandIn;
            if (emits && (law_flags & codecs::kLawHasBaseColour) == 0u) {
                path = SurfacePath::Unlit;
            } else if (run != nullptr && batch.mesh_row < run[1] && run[0] + batch.mesh_row < lightmaps.row_records.size()
                       && lightmaps.row_records[run[0] + batch.mesh_row] != kLightmapNone) {
                path = SurfacePath::Lightmapped;
            } else if (volume_lighting && volumes.active() && volume < volumes.candidates.size()) {
                path = SurfacePath::VolumeLit;
            } else if (volume == kDefaultIrradiance && lightmaps.active()) {
                path = SurfacePath::EngineDefaultIrradiance;
            } else if (emits) {
                path = SurfacePath::Emissive;
            }
            ++census.instances[static_cast<std::size_t>(path)];
            if (flat && (path == SurfacePath::Lightmapped || path == SurfacePath::VolumeLit)) ++census.flat_albedo;
            if (path == SurfacePath::Lightmapped) continue;
            const char* why = path != SurfacePath::StandIn           ? nullptr
                              : volumes.placement_volume.empty()      ? "the level has no irradiance volumes to place it against"
                              : volume < volumes.candidates.size()    ? "a volume-lit placement (a dynamic, or a static in a volume-lit entry), and the volume term is off"
                                                                      : "no irradiance volume is selected for this placement";
            census.rowless.push_back({static_cast<u32>(b), placement, path, why});
        }
    }
    return census;
}

}  // namespace echo::render
