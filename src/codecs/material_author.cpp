#include <echo/codecs/material_author.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/movable_rows.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace echo::codecs {
namespace {

void add_row(std::vector<std::pair<u64, u32>>& rows, std::pair<u64, u32> row) {
    if (std::find(rows.begin(), rows.end(), row) == rows.end()) rows.push_back(row);
}

std::optional<f32> scalar(const model::MaterialBody& body, std::string_view name) {
    const u64 key = static_cast<u64>(rad_hash(name));
    for (const auto& [param, value] : body.scalar_params) {
        if (static_cast<u64>(param) == key) return value;
    }
    return std::nullopt;
}

// Layered rows name their surface fields under layer 0.
void set_property_words(MaterialResource& res, const std::string& name, std::span<const u32> words) {
    const MatPropHandle* h = res.find_property(static_cast<u64>(rad_hash(name)));
    if (h == nullptr) h = res.find_property(static_cast<u64>(rad_hash("layer0." + name)));
    if (h == nullptr || !h->valid()) return;
    const std::size_t first = h->offset / 4;
    const std::size_t count = std::min<std::size_t>(words.size(), h->size / 4);
    if (h->offset % 4 != 0 || first + count > res.properties.size()) return;
    std::copy_n(words.begin(), count, res.properties.begin() + static_cast<std::ptrdiff_t>(first));
}

void set_property(MaterialResource& res, const std::string& name, std::initializer_list<f32> values) {
    std::vector<u32> words;
    for (f32 v : values) words.push_back(std::bit_cast<u32>(v));
    set_property_words(res, name, words);
}

// The row's stock map with the author's textures laid over it; the author's first binding of an input wins.
std::vector<std::pair<u64, u64>> texture_map(std::span<const std::pair<u64, u64>> authored, const MaterialFamily* family) {
    std::vector<std::pair<u64, u64>> map;
    if (family != nullptr) map.assign(family->bindings.begin(), family->bindings.end());
    std::vector<u64> laid;
    for (const auto& [input, texture] : authored) {
        if (std::find(laid.begin(), laid.end(), input) != laid.end()) continue;
        laid.push_back(input);
        const auto at = std::find_if(map.begin(), map.end(), [&](const auto& b) { return b.first == input; });
        if (at != map.end()) at->second = texture;
        else map.emplace_back(input, texture);
    }
    // CMap keys sorted as SIGNED 64-bit integers (MATERIAL_LAYOUTS.md 6.1).
    std::sort(map.begin(), map.end(), [](const auto& a, const auto& b) {
        return static_cast<std::int64_t>(a.first) < static_cast<std::int64_t>(b.first);
    });
    return map;
}

// basecolor.tint belongs to bakecolor (DM.MATERIAL.PARAM_BASECOLOR), so a param naming it is never applied.
std::vector<model::MaterialParam> authored_params(const model::MaterialBody& body) {
    std::vector<model::MaterialParam> params;
    for (const model::MaterialParam& p : body.params) {
        const u64 name = static_cast<u64>(p.name);
        if (name != static_cast<u64>(rad_hash("layer0.basecolor.tint")) && name != static_cast<u64>(rad_hash("basecolor.tint"))) params.push_back(p);
    }
    return params;
}

MaterialResource resource_before_params(const model::MaterialBody& body, std::span<const std::pair<u64, u64>> bindings,
                                        const MaterialFamily* family) {
    MaterialResource res;
    res.head_symbol = ~u64{0};
    const float colour[4] = {body.bakecolor.x, body.bakecolor.y, body.bakecolor.z, body.bakecolor.w};
    std::memcpy(res.color_bits, colour, sizeof colour);
    res.blend_mode = body.blendmode;
    res.material_type = body.mattype;
    res.texture_bindings = texture_map(bindings, family);
    res.flags = (family != nullptr ? family->flags : body.flags) & ~kMaterialOverridesTextures;
    if (!res.texture_bindings.empty()) res.flags |= kMaterialOverridesTextures;
    res.unk32_bits = kMaterialUnk32Bits;
    res.class_symbol = static_cast<u64>(rad_hash("generic"));
    res.tail412 = 1;
    for (MaterialTableDesc& d : res.desc) {
        d.flags = kMaterialTableFlags;
        d.grow = kMaterialTableGrow;
    }
    res.uv_sets = {static_cast<u64>(rad_hash("map1"))};   // entry 0 on 1,707/1,713

    for (std::size_t s = 0; s < 6; ++s) res.desc[s].capacity = 0;
    if (family == nullptr) return res;

    res.properties.assign(family->properties.begin(), family->properties.end());
    for (const auto& [name, packed] : family->handles) {
        MatPropHandle h;
        h.offset = static_cast<std::uint32_t>(packed);
        h.size = static_cast<std::uint16_t>(packed >> 32);
        h.colorspace = static_cast<std::uint16_t>(packed >> 48);
        res.prop_handles.emplace_back(name, h);
    }
    set_property(res, "basecolor.tint", {body.bakecolor.x, body.bakecolor.y, body.bakecolor.z});
    const std::optional<f32> er = scalar(body, "emissive.r"), eg = scalar(body, "emissive.g"), eb = scalar(body, "emissive.b");
    const bool imported_emitter = er && eg && eb && std::max({*er, *eg, *eb}) > 0.f;
    // A glow edit in the editor replaces the file's emissive scalars with the row's glow params (P2 routing).
    const bool edited_glow = std::any_of(body.params.begin(), body.params.end(), [](const model::MaterialParam& p) {
        static const std::array<Symbol64, 4> kIntensities = {rad_hash("emissive.intensity"), rad_hash("layer0.emissive.intensity"),
                                                             rad_hash("layer0_emissive_intensity"), rad_hash("emissivescale")};
        return std::find(kIntensities.begin(), kIntensities.end(), p.name) != kIntensities.end() && p.value[0] > 0.f;
    });
    // A stock-family row's surface look (15452003B5EDFAB6/4: near-mirror specular) reflects the arena's green neon.
    // An import draws with its own values only; a body that wears the stock family on purpose (converted from a stock
    // material, or wear_stock_family: nothing of its own left) keeps the row's look.
    const model::BodyLook look = g_mutant_look_from_scalars ? model::legacy_body_look(body) : body.look;
    if (look == model::BodyLook::OwnLook) {
        // Identity on a bound data map: the shader adds the offsets to it and scales by the intensities.
        set_property(res, "specular.metallicoffset", {0.f});
        set_property(res, "specular.sqrtroughness", {1.f});
        set_property(res, "specular.basecolortintoffset", {0.f});
        set_property(res, "specular.diffuseintensity", {1.f});
        // The rows enable emission with the default specular texture, pure green, bound as the emissive map.
        const u32 off = 0u;
        // The game adds the row's emissive tint (teal 0, 0.26, 0.06 at 0.6) whatever the flag says: his dark
        // "Ceiling Grid" glowed teal in game only. Intensity and tint go to zero with the flag.
        if (edited_glow) {
            const u32 on = 1u;
            set_property_words(res, "emissive.enabled", {&on, 1});
        } else if (!imported_emitter) {
            set_property_words(res, "emissive.enabled", {&off, 1});
            set_property(res, "emissive.intensity", {0.f});
            set_property(res, "emissive.tint", {0.f, 0.f, 0.f});
        }
        const u64 white = static_cast<u64>(rad_hash("common_white"));
        for (const char* input : {"layer0_emissive_map", "layer1_emissive_map", "layer2_emissive_map"}) {
            const u64 key = static_cast<u64>(rad_hash(input));
            if (std::any_of(bindings.begin(), bindings.end(), [&](const auto& b) { return b.first == key; })) continue;
            for (auto& [bound_input, texture] : res.texture_bindings) {
                if (bound_input == key) texture = white;
            }
        }
    }
    const bool data_map = std::any_of(bindings.begin(), bindings.end(), [](const auto& b) { return is_data_map_input(b.first); });
    if (!data_map) {
        if (const std::optional<f32> metallic = scalar(body, "metallicFactor")) {
            set_property(res, "specular.metallicoffset", {std::clamp(*metallic, 0.f, 1.f)});
        }
    }
    // The file's roughness always wins (owner, E6), even though below 1 the level's reflection probes join the
    // specular sum. glTF roughness is perceptual and squares to the GGX alpha, as the engine's sqrt roughness does,
    // so it carries over unchanged. On a bound data map the shader multiplies it by the map's G, as glTF does.
    if (const std::optional<f32> roughness = scalar(body, "roughnessFactor")) {
        set_property(res, "specular.sqrtroughness", {std::clamp(*roughness, 0.f, 1.f)});
    }
    // The rows' rim term (layerN.rimlighting, a teal fresnel at grazing angles) drew green on his ceiling tiles up
    // close. An import never carries one, even wearing a stock row's look; only a converted stock material keeps it.
    // Intensity and tint go to zero too, so a shader that ignores the flag still adds nothing.
    if (!body.converted_from) {
        const u32 off = 0u;
        for (const char* layer : {"layer0.", "layer1.", "layer2.", "layer3."}) {
            const std::string rim = std::string(layer) + "rimlighting.";
            set_property_words(res, rim + "enabled", {&off, 1});
            set_property(res, rim + "intensity", {0.f});
            set_property(res, rim + "tint", {0.f, 0.f, 0.f});
        }
    }
    // An imported emitter (model_import carry_emission) glows on rows that have the glow handles; a row without
    // them has nowhere to put it and draws unlit by emission.
    if (imported_emitter) {
        const f32 peak = std::max({*er, *eg, *eb});
        const u32 on = 1u;
        set_property_words(res, "emissive.enabled", {&on, 1});
        set_property(res, "emissive.tint", {*er / peak, *eg / peak, *eb / peak});
        set_property(res, "emissive.intensity", {peak});
    }
    // A bool property: stock writes the integer 1 (287/287 on row 15452003B5EDFAB6/4), not float bits.
    const bool normal_map = std::any_of(res.texture_bindings.begin(), res.texture_bindings.end(), [](const auto& b) { return is_normal_map_input(b.first); });
    const u32 enabled = normal_map ? 1u : 0u;
    set_property_words(res, "normalmap.enabled", {&enabled, 1});
    return res;
}

}  // namespace

MaterialResource material_resource_from_body(const model::MaterialBody& body, std::span<const std::pair<u64, u64>> bindings,
                                             const MaterialFamily* family) {
    MaterialResource res = resource_before_params(body, bindings, family);
    // All or nothing: a refused set leaves the family blob, and authored_params_status names the refusal.
    (void)apply_material_params(res, authored_params(body));
    return res;
}

Status authored_params_status(const model::MaterialBody& body, std::span<const std::pair<u64, u64>> bindings, const MaterialFamily* family) {
    MaterialResource res = resource_before_params(body, bindings, family);
    return apply_material_params(res, authored_params(body));
}

std::vector<u8> author_material(const model::MaterialBody& body, std::span<const std::pair<u64, u64>> bindings,
                                const MaterialFamily* family) {
    return encode_material_resource(material_resource_from_body(body, bindings, family));
}

model::MaterialBody wear_stock_family(model::MaterialBody body, const MaterialFamily& family) {
    body.look = model::BodyLook::StockLook;
    body.bindings.clear();
    body.stock_textures.clear();
    body.scalar_params.clear();
    for (const char* name : {"basecolor.tint", "layer0.basecolor.tint"}) {
        const u64 key = static_cast<u64>(rad_hash(name));
        const auto handle = std::find_if(family.handles.begin(), family.handles.end(), [&](const auto& h) { return h.first == key; });
        if (handle == family.handles.end()) continue;
        const auto offset = static_cast<std::uint32_t>(handle->second);
        const auto size = static_cast<std::uint16_t>(handle->second >> 32);
        const std::size_t first = offset / 4;
        if (offset % 4 == 0 && size >= 12 && first + 3 <= family.properties.size()) {
            const auto channel = [&](std::size_t i) { return std::bit_cast<f32>(family.properties[first + i]); };
            body.bakecolor = Vec4{channel(0), channel(1), channel(2), 1.f};
        }
        break;
    }
    return body;
}

std::vector<std::pair<u64, u32>> document_material_rows(const model::Document& doc, ResourceId material) {
    std::vector<std::pair<u64, u32>> rows;
    const auto table_name = static_cast<u64>(rad_hash(static_instance_emitter().type_name));
    const model::OpaqueBody* table = nullptr;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && static_cast<u64>(r.name) == table_name) table = std::get_if<model::OpaqueBody>(&r.body);
    }
    if (table == nullptr) return rows;
    Result<std::vector<u8>> bytes = static_instance_model_from_body(*table);
    if (!bytes.has_value()) return rows;
    Result<StaticInstanceResource> si = decode_static_instance_resource(bytes.value());
    if (!si.has_value()) return rows;
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr) continue;
        for (const StaticInstanceAsset& a : si.value().assets) {
            if (a.model != static_cast<u64>(r.name)) continue;
            const auto add = [&](std::size_t i, ResourceId drawn_with) {
                const std::size_t at = std::size_t{a.first_shaderset} + i;
                if (drawn_with != material || i >= a.shaderset_row_count || at >= si.value().shadersets.size()) return;
                const KeyValue64& row = si.value().shadersets[at];
                const std::pair<u64, u32> key{row.key, static_cast<u32>(row.value & 0xFFFFFFFFu)};
                if (std::find(rows.begin(), rows.end(), key) == rows.end()) rows.push_back(key);
            };
            const std::size_t near_draws = mesh->submeshes.size();
            for (std::size_t i = 0; i < near_draws; ++i) add(i, mesh->submeshes[i].material);
            if (mesh->lod_tiers.empty() || a.shaderset_row_count == 0) continue;
            // A detail level's draws follow. Only the export writes their own rows; until then they take the near draw's.
            const auto mesh_of = [&doc](ResourceId id) -> const model::MeshBody* {
                const model::Resource* found = model::find_resource(doc, id);
                return found != nullptr ? std::get_if<model::MeshBody>(&found->body) : nullptr;
            };
            const std::vector<std::uint32_t> sources = draw_row_sources(*mesh, mesh_of);
            std::size_t draw = near_draws;
            for (const model::MeshLodBand& band : mesh->lod_tiers) {
                const model::MeshBody* level = mesh_of(band.mesh);
                if (level == nullptr) break;
                for (std::size_t k = 0; k < level->submeshes.size() && draw < sources.size(); ++k, ++draw) {
                    const std::size_t row = draw < a.shaderset_row_count ? draw : std::min<std::size_t>(sources[draw], a.shaderset_row_count - 1);
                    add(row, level->submeshes[k].material);
                }
            }
        }
    }
    return rows;
}

// The shaderset rows each material is drawn with by the level's stock models: run row i of a
// static-instance asset is its model's shaderset row i, which names one of the model's materials.
std::unordered_map<u64, std::vector<std::pair<u64, u32>>> stock_model_rows(const model::Document& doc, const StockFileRead& stock) {
    std::unordered_map<u64, std::vector<std::pair<u64, u32>>> rows;
    const auto table_name = static_cast<ResourceNameHash>(rad_hash(static_instance_emitter().type_name));
    const model::Resource* table = nullptr;
    std::unordered_set<u64> document_meshes;
    std::unordered_map<u64, const model::ModelEditBody*> model_edits;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == table_name) table = &r;
        if (r.kind == model::ResourceKind::Mesh) document_meshes.insert(static_cast<u64>(r.name));
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) model_edits.emplace(static_cast<u64>(r.name), edit);
    }
    const auto* body = table != nullptr ? std::get_if<model::OpaqueBody>(&table->body) : nullptr;
    if (body == nullptr) return rows;
    Result<std::vector<u8>> bytes = static_instance_model_from_body(*body);
    if (!bytes.has_value()) return rows;
    Result<StaticInstanceResource> si = decode_static_instance_resource(bytes.value());
    if (!si.has_value()) return rows;
    std::vector<u8> header;
    for (const StaticInstanceAsset& a : si.value().assets) {
        // A made-unique copy draws its root's rows with the root's materials swapped for its own copies.
        const auto edit = model_edits.find(a.model);
        const model::ModelEditBody* copy = edit != model_edits.end() ? edit->second : nullptr;
        const u64 file = copy != nullptr ? static_cast<u64>(copy->base) : a.model;
        if (document_meshes.contains(a.model) || !stock(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), file, header)) continue;
        Result<ModelLoadFacts> facts = model_load_facts(header);
        if (!facts.has_value()) continue;
        const ModelLoadFacts& f = facts.value();
        for (std::size_t i = 0; i < a.shaderset_row_count && i < f.shaderset_materials.size(); ++i) {
            const std::size_t at = std::size_t{a.first_shaderset} + i;
            if (at >= si.value().shadersets.size() || f.shaderset_materials[i] >= f.materials.size()) continue;
            u64 material = f.materials[f.shaderset_materials[i]];
            if (copy != nullptr) {
                const auto swapped = std::ranges::find_if(copy->materials, [&](const auto& m) { return static_cast<u64>(m.first) == material; });
                if (swapped != copy->materials.end()) material = static_cast<u64>(swapped->second);
            }
            const KeyValue64& row = si.value().shadersets[at];
            add_row(rows[material], {row.key, static_cast<u32>(row.value & 0xFFFFFFFFu)});
        }
    }
    return rows;
}

std::unordered_set<u64> movable_models(const model::Document& doc) {
    std::unordered_set<u64> drawn;
    const CsNameHash system = system_of_type("CInstanceModelCRWin10");
    const std::optional<FieldId> asset = record_field_id(system, "asset");
    if (!asset.has_value()) return drawn;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != system) continue;
            for (const auto& [field, value] : comp.fields) {
                const Symbol64* named = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (named != nullptr) drawn.insert(static_cast<u64>(*named));
            }
        }
    }
    return drawn;
}

// Row i of a movable's model file is the row the game binds for the model's shaderset i, as ModelDraws::row reads it.
std::unordered_map<u64, std::vector<std::pair<u64, u32>>> stock_movable_rows(const model::Document& doc, const StockFileRead& stock) {
    std::unordered_map<u64, std::vector<std::pair<u64, u32>>> rows;
    std::unordered_set<u64> document_meshes;
    std::unordered_map<u64, const model::ModelEditBody*> model_edits;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Mesh) document_meshes.insert(static_cast<u64>(r.name));
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) model_edits.emplace(static_cast<u64>(r.name), edit);
    }
    const std::unordered_set<u64> drawn = movable_models(doc);
    std::vector<u64> models(drawn.begin(), drawn.end());
    std::ranges::sort(models);   // a material two movables draw lists their rows in one order on every run
    std::vector<u8> header;
    for (const u64 model : models) {
        const auto edit = model_edits.find(model);
        const model::ModelEditBody* copy = edit != model_edits.end() ? edit->second : nullptr;
        const u64 file = copy != nullptr ? static_cast<u64>(copy->base) : model;
        if (document_meshes.contains(model) || !stock(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), file, header)) continue;
        Result<ModelLoadFacts> facts = model_load_facts(header);
        if (!facts.has_value()) continue;
        const ModelLoadFacts& f = facts.value();
        for (std::size_t i = 0; i < f.shaderset_rows.size() && i < f.shaderset_materials.size(); ++i) {
            const auto [shaderset, element] = f.shaderset_rows[i];
            if (shaderset == 0 || f.shaderset_materials[i] >= f.materials.size()) continue;
            u64 material = f.materials[f.shaderset_materials[i]];
            if (copy != nullptr) {
                const auto swapped = std::ranges::find_if(copy->materials, [&](const auto& m) { return static_cast<u64>(m.first) == material; });
                if (swapped != copy->materials.end()) material = static_cast<u64>(swapped->second);
            }
            add_row(rows[material], {shaderset, element});
        }
    }
    return rows;
}

const MaterialFamily* document_material_family(const model::Document& doc, ResourceId material, const StockFileRead* stock) {
    std::vector<std::pair<u64, u32>> rows = document_material_rows(doc, material);
    const model::Resource* res = rows.empty() && stock != nullptr ? model::find_resource(doc, material) : nullptr;
    const auto* body = res != nullptr ? std::get_if<model::MaterialBody>(&res->body) : nullptr;
    if (body != nullptr && body->converted_from) {
        const auto stock_rows = stock_model_rows(doc, *stock);
        if (const auto it = stock_rows.find(static_cast<u64>(res->name)); it != stock_rows.end()) rows = it->second;
        const auto movable_rows = stock_movable_rows(doc, *stock);
        if (const auto it = movable_rows.find(static_cast<u64>(res->name)); it != movable_rows.end())
            for (const auto& row : it->second) add_row(rows, row);
    }
    return rows.empty() ? nullptr : material_family(rows.front().first, rows.front().second);
}

}  // namespace echo::codecs
