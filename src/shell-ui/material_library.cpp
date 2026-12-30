#include <ui/material_library.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/block_compress.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/platform_types.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/importers/texture_cache.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/renderer/shaderset_link.hpp>

namespace echo::ui {
namespace {

constexpr u64 kUnbound = ~u64{0};

constexpr u16 kBlendOpaque = 0;
constexpr u32 kDoubleSided = 1u;               // material flags bit 0
constexpr std::size_t kMaterialFixedBytes = 424;   // header: blend_mode@24, material_type@26, flags@28
constexpr u16 kMaterialTypeTranslucent = 2;   // transparent pass
constexpr u16 kBlendAlpha = 7;                // SRC_ALPHA, INV_SRC_ALPHA
constexpr u16 kBlendAlphaToCoverage = 15;
constexpr u16 kBlendGlass = 12;               // ui::pass_of's Glass
constexpr u16 kMaterialTypeAlphaTested = 10;  // the engine's Opaque Alpha-Tested bucket (preview bucket_of)

// The same class the row table records for its translucent stock materials: transparent pass, blending on.
bool draws_blended(u16 mattype, u16 blendmode) {
    return codecs::convert_class_bit(mattype, blendmode) == codecs::convert_class_bit(kMaterialTypeTranslucent, kBlendAlpha);
}

bool draws_alpha_tested(u16 mattype, u16 blendmode) {
    if (codecs::material_type_is_transparent(mattype)) return false;
    const std::optional<codecs::EngineBlendState> state = codecs::engine_blend_state(blendmode);
    return mattype == kMaterialTypeAlphaTested || (state && state->alpha_to_coverage);
}

// The pass state most of `candidates` share; a tie goes to the lowest material key, so the pick is stable.
std::optional<StockTemplate> most_common(std::span<const StockTemplate> candidates) {
    const auto same = [](const StockTemplate& a, const StockTemplate& b) {
        return a.mattype == b.mattype && a.blendmode == b.blendmode && a.flags == b.flags;
    };
    std::optional<StockTemplate> best;
    std::ptrdiff_t best_count = 0;
    for (const StockTemplate& c : candidates) {
        const std::ptrdiff_t count = std::count_if(candidates.begin(), candidates.end(), [&](const StockTemplate& o) { return same(o, c); });
        if (!best || count > best_count || (count == best_count && c.material < best->material)) {
            best = c;
            best_count = count;
        }
    }
    return best;
}

void wear_template(importers::ImportedMaterial& material, const StockTemplate& stock) {
    material.body.mattype = stock.mattype;
    material.body.blendmode = stock.blendmode;
    const bool keep_sided = importers::detail::import_fix_mutant() != importers::detail::ImportFixMutant::TemplateClearsDoubleSided;
    material.body.flags = keep_sided ? (stock.flags & ~kDoubleSided) | (material.body.flags & kDoubleSided) : stock.flags;
}

std::optional<StockTemplate> most_common_glass(std::span<const StockTemplate> blended) {
    std::vector<StockTemplate> glass;
    std::copy_if(blended.begin(), blended.end(), std::back_inserter(glass), [](const StockTemplate& t) { return t.blendmode == kBlendGlass; });
    return most_common(glass);
}

u64 material_type_hash() {
    return static_cast<u64>(rad_hash(std::string(codecs::type_name(codecs::Platform::Win10, codecs::AssetType::Material))));
}

std::unordered_set<u64> input_names(std::initializer_list<const char*> tokens) {
    std::unordered_set<u64> out;
    for (const char* token : tokens) {
        const std::string t(token);
        out.insert(static_cast<u64>(rad_hash(t)));
        out.insert(static_cast<u64>(rad_hash("shading_" + t)));
        for (int layer = 0; layer < 4; ++layer) out.insert(static_cast<u64>(rad_hash("layer" + std::to_string(layer) + "_" + t)));
    }
    return out;
}

const std::unordered_set<u64>& normal_inputs() {
    static const std::unordered_set<u64> names = input_names({"normal_map", "normalmap_map", "composite_normals", "normalmap"});
    return names;
}

const std::unordered_set<u64>& data_inputs() {
    static const std::unordered_set<u64> names = input_names({"specular_map", "composite_specular", "specmap", "composite_components"});
    return names;
}

// The lowest layer wins: layer 0 is the surface a single-layer import paints.
void take(u64& slot, u16& slot_layer, const render::ShaderInput& in) {
    if (slot == 0 || in.layer < slot_layer) {
        slot = in.inputname;
        slot_layer = in.layer;
    }
}

StockMaterial describe(importers::ShadersetRow row, u32 uses, const render::ShaderSetElement& element) {
    StockMaterial m;
    m.row = row;
    m.uses = uses;
    u16 base_layer = 0, normal_layer = 0, data_layer = 0;
    for (const render::ShaderInput& in : element.inputs) {
        m.layers = std::max<u16>(m.layers, static_cast<u16>(in.layer + 1));
        if (in.engineresource != 0) continue;
        if (render::classify_shader_input(in.inputname) == render::InputRole::BaseColour) {
            const bool first = m.base_input == 0 || in.layer < base_layer;
            take(m.base_input, base_layer, in);
            if (first) m.base_texture = in.textureassetid == kUnbound ? 0 : in.textureassetid;
        } else if (normal_inputs().contains(in.inputname)) {
            take(m.normal_input, normal_layer, in);
        } else if (data_inputs().contains(in.inputname)) {
            take(m.data_input, data_layer, in);
        }
    }
    const u32 index = static_cast<u32>(row.element & 0xFFFFFFFFu);
    m.label = foundation::id_name(row.shaderset, foundation::IdKind::Shaderset) + " / element " + std::to_string(index);
    m.glow = codecs::row_glows(row.shaderset, index);
    m.lit = codecs::row_gi_slices(row.shaderset, index) > 0;
    const u16 classes = codecs::row_convert_classes(row.shaderset, index);
    m.translucent = (classes & codecs::convert_class_bit(kMaterialTypeTranslucent, kBlendAlpha)) != 0;
    m.cutout = (classes & codecs::convert_class_bit(codecs::kMaterialTypeOpaque, kBlendAlphaToCoverage)) != 0;
    return m;
}

bool binds(const importers::ImportedMaterial& m, std::string_view input) {
    const u64 hash = static_cast<u64>(rad_hash(input));
    return std::any_of(m.body.bindings.begin(), m.body.bindings.end(),
                       [&](const model::TextureBinding& b) { return static_cast<u64>(b.input_name) == hash; });
}

bool emits(const importers::ImportedMaterial& m) {
    return std::any_of(m.body.scalar_params.begin(), m.body.scalar_params.end(), [](const auto& p) {
        return (p.first == rad_hash("emissive.r") || p.first == rad_hash("emissive.g") || p.first == rad_hash("emissive.b")) && p.second > 0.f;
    });
}

// Sets a scalar of the row's property blob when the family has it; a param the family lacks would refuse the set.
bool set_family_scalar(importers::ImportedMaterial& material, const StockMaterial& family, const char* name, f32 value) {
    const codecs::MaterialFamily* stock = codecs::material_family(family.row.shaderset, static_cast<u32>(family.row.element & 0xFFFFFFFFu));
    if (stock == nullptr) return false;
    const u64 key = static_cast<u64>(rad_hash(name));
    const bool scalar = std::any_of(stock->handles.begin(), stock->handles.end(),
                                    [&](const auto& h) { return h.first == key && static_cast<u16>(h.second >> 32) == 4; });
    if (!scalar) return false;
    model::MaterialParam p;
    p.name = static_cast<Symbol64>(key);
    p.count = 1;
    p.value = {value, 0.f, 0.f, 0.f};
    material.body.params.push_back(p);
    return true;
}

bool is_data_input(u64 name) {
    for (const char* source : {"metallicroughness", "specular", "roughness"}) {
        if (name == static_cast<u64>(rad_hash(source))) return true;
    }
    return false;
}

}  // namespace

Result<std::vector<StockMaterial>> stock_materials(const model::Document& doc, const ShadersetBytes& fetch,
                                                   const codecs::StockFileRead& stock) {
    using Out = std::vector<StockMaterial>;
    std::map<std::pair<u64, u32>, std::vector<u64>> drawn_by;   // row -> the stock materials it draws
    if (stock) {
        for (const auto& [material, material_rows] : codecs::stock_model_rows(doc, stock)) {
            for (const std::pair<u64, u32>& r : material_rows) drawn_by[r].push_back(material);
        }
    }
    std::unordered_map<u64, std::optional<StockTemplate>> heads;   // a stock material can draw several rows
    const auto head_of = [&](u64 key) -> const std::optional<StockTemplate>& {
        const auto [at, fresh] = heads.try_emplace(key);
        if (fresh) {
            std::vector<u8>        bytes;
            codecs::MaterialReader reader;
            std::string            error;
            if (stock(material_type_hash(), key, bytes) && reader.decode(bytes, error)) {
                const codecs::MaterialResource& r = reader.resource();
                at->second = StockTemplate{key, r.material_type, r.blend_mode, r.flags & ~codecs::kMaterialOverridesTextures};
            }
        }
        return at->second;
    };
    Result<std::vector<std::pair<importers::ShadersetRow, u32>>> rows = importers::level_shaderset_rows(doc);
    if (!rows.has_value()) return Result<Out>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
    std::unordered_map<u64, std::vector<render::ShaderSetElement>> decoded;
    std::unordered_map<u64, std::unordered_map<u64, std::vector<u64>>> models_of;   // shaderset -> element -> models
    if (Result<std::vector<importers::ShadersetRowUser>> users = importers::level_shaderset_row_users(doc); users.has_value()) {
        for (const importers::ShadersetRowUser& u : users.value()) {
            std::vector<u64>& models = models_of[u.row.shaderset][u.row.element];
            if (std::find(models.begin(), models.end(), u.model) == models.end()) models.push_back(u.model);
        }
    }
    Out out;
    for (const auto& [row, uses] : rows.value()) {
        auto found = decoded.find(row.shaderset);
        if (found == decoded.end()) {
            std::vector<u8>                       bytes;
            std::vector<render::ShaderSetElement> elements;
            std::string                           error;
            if (!fetch(row.shaderset, bytes) || !render::decode_shaderset(bytes, elements, error)) elements.clear();
            found = decoded.emplace(row.shaderset, std::move(elements)).first;
        }
        const u32 element = static_cast<u32>(row.element & 0xFFFFFFFFu);
        if (element >= found->second.size()) continue;
        StockMaterial& m = out.emplace_back(describe(row, uses, found->second[element]));
        if (const auto set = models_of.find(row.shaderset); set != models_of.end()) {
            if (const auto models = set->second.find(row.element); models != set->second.end()) m.models = models->second;
        }
        if (stock) {
            std::vector<StockTemplate> blended, tested;
            if (const auto drawn = drawn_by.find({row.shaderset, element}); drawn != drawn_by.end()) {
                for (u64 key : drawn->second) {
                    const std::optional<StockTemplate>& head = head_of(key);
                    if (!head) continue;
                    if (draws_blended(head->mattype, head->blendmode)) blended.push_back(*head);
                    else if (draws_alpha_tested(head->mattype, head->blendmode)) tested.push_back(*head);
                }
            }
            m.blend_template = most_common(blended);
            m.mask_template = most_common(tested);
            m.glass_template = most_common_glass(blended);
            m.translucent = m.blend_template.has_value();
            m.cutout = m.mask_template.has_value();
        }
    }
    return Result<Out>(std::move(out));
}

bool takes_colour(const StockMaterial& family) {
    const codecs::MaterialFamily* stock = codecs::material_family(family.row.shaderset, static_cast<u32>(family.row.element & 0xFFFFFFFFu));
    return stock != nullptr && std::ranges::any_of(stock->handles, [](const auto& h) {
        return h.first == static_cast<u64>(rad_hash("basecolor.tint")) || h.first == static_cast<u64>(rad_hash("layer0.basecolor.tint"));
    });
}

std::optional<std::size_t> closest_family(std::span<const StockMaterial> families, const importers::ImportedMaterial& material) {
    const bool wants_normal = binds(material, "normal");
    const bool wants_data = binds(material, "metallicroughness") || binds(material, "specular") || binds(material, "roughness");
    // An emitter wins on a glowing material. Otherwise a lit row (one whose PS samples the GI array) outranks every texture
    // match: the game gives a paged static drawn by any other row no baked light at all (BAKEPARITY.md).
    const bool wants_glow = emits(material);
    // Combat levels' most used rows carry a surface of their own and no colour setting: a shape on one is dark metal
    // whatever its colour.
    const Vec4& colour = material.body.bakecolor;
    const bool wants_colour = !binds(material, "basecolor") || colour.x != 1.f || colour.y != 1.f || colour.z != 1.f;
    const auto alpha_fits = [&](const StockMaterial& f) {
        return f.base_input != 0 && (material.alpha == importers::MaterialAlpha::Blend ? f.blend_template : f.mask_template).has_value();
    };
    const bool wants_alpha = material.alpha != importers::MaterialAlpha::Opaque && std::any_of(families.begin(), families.end(), alpha_fits);
    std::optional<std::size_t> best;
    int best_score = 0;
    for (std::size_t i = 0; i < families.size(); ++i) {
        const StockMaterial& f = families[i];
        if (f.base_input == 0 || (wants_alpha && !alpha_fits(f))) continue;
        const int glow_score = wants_glow && f.glow ? 16 : 0;
        const int glass_score = material.glass && f.glass_template ? 32 : 0;
        const int colour_score = wants_colour && takes_colour(f) ? 4 : 0;
        const int score = 4 + glass_score + glow_score + colour_score + (f.lit ? 8 : 0) + (wants_normal && f.normal_input ? 2 : 0) + (wants_data && f.data_input ? 1 : 0);
        if (score > best_score) {   // strictly greater: the list is most used first
            best = i;
            best_score = score;
        }
    }
    return best;
}

std::optional<std::size_t> closest_lit_family(std::span<const StockMaterial> families, const StockMaterial& current, const model::MaterialBody& body) {
    const auto bound = [&](u64 input) {
        return input != 0 && std::any_of(body.bindings.begin(), body.bindings.end(),
                                         [&](const model::TextureBinding& b) { return static_cast<u64>(b.input_name) == input; });
    };
    const bool wants_normal = bound(current.normal_input), wants_data = bound(current.data_input);
    const bool blended = draws_blended(body.mattype, body.blendmode);
    const bool tested = !blended && draws_alpha_tested(body.mattype, body.blendmode);
    std::optional<std::size_t> best;
    int best_score = 0;
    for (std::size_t i = 0; i < families.size(); ++i) {
        const StockMaterial& f = families[i];
        if (!f.lit || f.base_input == 0 || f.glow != current.glow) continue;
        if ((blended && !f.blend_template) || (tested && !f.mask_template)) continue;
        const int score = 1 + (wants_normal && f.normal_input ? 2 : 0) + (wants_data && f.data_input ? 1 : 0);
        if (score > best_score) {   // strictly greater: the list is most used first
            best = i;
            best_score = score;
        }
    }
    return best;
}

model::MaterialBody rebind_family(const model::MaterialBody& body, const StockMaterial& from, const StockMaterial& to) {
    const u64 emissive_map = static_cast<u64>(rad_hash("layer0_emissive_map"));
    model::MaterialBody out = body;
    out.bindings.clear();
    std::unordered_set<u64> taken;
    for (model::TextureBinding b : body.bindings) {
        const u64 source = static_cast<u64>(b.input_name);
        const u64 target = source == from.base_input     ? to.base_input
                           : source == from.normal_input ? to.normal_input
                           : source == from.data_input   ? to.data_input
                           : source == emissive_map      ? emissive_map
                                                         : 0;
        if (target == 0 || !taken.insert(target).second) continue;
        b.input_name = static_cast<Symbol64>(target);
        out.bindings.push_back(b);
    }
    const codecs::MaterialFamily* stock = codecs::material_family(to.row.shaderset, static_cast<u32>(to.row.element & 0xFFFFFFFFu));
    std::erase_if(out.params, [&](const model::MaterialParam& p) {
        return stock == nullptr || std::none_of(stock->handles.begin(), stock->handles.end(),
                                                [&](const auto& h) { return h.first == static_cast<u64>(p.name); });
    });
    return out;
}

std::string texture_alpha_sentence(std::string_view material, bool cut_out) {
    return "'" + std::string(material) + "' has a base map with " + (cut_out ? "on/off" : "graded")
           + " transparency, but the file draws it opaque.";
}

std::optional<std::string> bind_to_family(importers::ImportedMaterial& material, const StockMaterial& family, std::vector<std::string>* notes) {
    const u64 basecolor = static_cast<u64>(rad_hash("basecolor"));
    const u64 normal = static_cast<u64>(rad_hash("normal"));
    const u64 emissive = static_cast<u64>(rad_hash("emissive"));
    std::vector<model::TextureBinding> kept;
    std::vector<int>                   kept_textures;
    std::unordered_set<u64>            taken;
    for (std::size_t i = 0; i < material.body.bindings.size(); ++i) {
        const u64 source = static_cast<u64>(material.body.bindings[i].input_name);
        const u64 target = source == basecolor ? family.base_input
                           : source == normal  ? family.normal_input
                           : source == emissive ? static_cast<u64>(rad_hash("layer0_emissive_map"))
                           : is_data_input(source) ? family.data_input
                                                   : 0;
        if (target == 0 || !taken.insert(target).second) continue;
        model::TextureBinding b = material.body.bindings[i];
        b.input_name = static_cast<Symbol64>(target);
        kept.push_back(b);
        kept_textures.push_back(i < material.binding_textures.size() ? material.binding_textures[i] : -1);
    }
    material.body.bindings = std::move(kept);
    material.binding_textures = std::move(kept_textures);
    material.body.mattype = codecs::kMaterialTypeOpaque;
    material.body.blendmode = kBlendOpaque;

    const u64 scale_key = static_cast<u64>(rad_hash("normalTexture.scale"));
    auto& scalars = material.body.scalar_params;
    if (const auto scale = std::find_if(scalars.begin(), scalars.end(), [&](const auto& s) { return static_cast<u64>(s.first) == scale_key; });
        scale != scalars.end()) {
        const f32 value = scale->second;
        scalars.erase(scale);
        const bool set = family.normal_input != 0 && (set_family_scalar(material, family, "normalmap.intensity", value)
                                                      || set_family_scalar(material, family, "layer0.normalmap.intensity", value));
        if (!set && family.normal_input != 0 && notes != nullptr) {
            char text[32];
            std::snprintf(text, sizeof text, "%g", value);
            notes->push_back("'" + material.name + "' asks for normal strength " + text
                             + " in the file, but its game shader has no normal strength setting, so the normal map draws at full strength.");
        }
    }

    if (material.alpha == importers::MaterialAlpha::Blend) {
        if (!family.blend_template && material.glass) {
            material.body.bakecolor.w = 1.f;
            return "'" + material.name + "' is glass in the file (Transmission), but no game material that draws "
                   "see-through fits this model, so it imports opaque.";
        }
        if (!family.blend_template) {
            return "'" + material.name + "' is see-through in the file (alpha BLEND), but no game material that draws "
                   "translucent fits this model, so it imports opaque.";
        }
        wear_template(material, material.glass && family.glass_template ? *family.glass_template : *family.blend_template);
        set_family_scalar(material, family, "opacityscale", material.body.bakecolor.w);
    } else if (material.alpha == importers::MaterialAlpha::Mask) {
        if (!family.mask_template) {
            return "'" + material.name + "' has cut-out alpha in the file (alpha MASK), but no game material that draws "
                   "alpha-tested fits this model, so it imports opaque.";
        }
        wear_template(material, *family.mask_template);
        set_family_scalar(material, family, "opacitythreshold", material.alpha_cutoff);
    }
    return std::nullopt;
}

std::vector<codecs::MeshVertexElement> imported_vertex_elements(std::span<const model::MeshBody> parts) {
    // The encoder writes one fixed element table; a three-vertex body yields it without restating its constants.
    static const std::vector<codecs::MeshVertexElement> full = [] {
        model::MeshBody probe;
        probe.positions = {{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}};
        probe.normals.assign(3, Vec3{0.f, 0.f, 1.f});
        probe.tangents.assign(3, Vec4{1.f, 0.f, 0.f, 1.f});
        probe.uv0.assign(3, Vec2{0.f, 0.f});
        probe.uv1_lightmap.assign(3, Vec2{0.f, 0.f});
        probe.colors_rgba8.assign(3, 0xFFFFFFFFu);
        probe.indices = {0, 1, 2};
        probe.submeshes.push_back(model::MeshSubmesh{0, 3, {}});
        const u64 name = 1;
        const u32 index = 0;
        Result<codecs::MeshImage> image = codecs::mesh_image_from_body(probe, std::span<const u64>(&name, 1), std::span<const u32>(&index, 1));
        if (!image.has_value() || image.value().resource.vertex_buffers.empty()) return std::vector<codecs::MeshVertexElement>{};
        return image.value().resource.vertex_buffers.front().elements;
    }();
    if (parts.empty()) return {};
    const bool colours = std::all_of(parts.begin(), parts.end(), [](const model::MeshBody& p) { return !p.colors_rgba8.empty(); });
    const bool tangents = std::all_of(parts.begin(), parts.end(), [](const model::MeshBody& p) { return !p.tangents.empty(); });
    std::vector<codecs::MeshVertexElement> out;
    for (const codecs::MeshVertexElement& e : full) {
        if (!colours && e.usage == static_cast<u8>(codecs::MeshUsage::Color)) continue;
        if (!tangents && e.usage == static_cast<u8>(codecs::MeshUsage::Tangent)) continue;
        out.push_back(e);
    }
    return out;
}

std::vector<StockMaterial> catalog_candidates(const importers::ResourceCatalog& catalog, const codecs::StockFileRead& stock,
                                              const ShadersetBytes& fetch, std::span<const codecs::MeshVertexElement> layout, u8 level_k,
                                              bool blend) {
    if (!stock || !fetch) return {};
    const bool vs_gate = importers::detail::import_fix_mutant() != importers::detail::ImportFixMutant::NoVsGate;
    std::unordered_map<u64, std::optional<std::vector<u8>>> sets;   // shaderset -> bytes, nullopt when unreadable
    const auto set_bytes = [&](u64 shaderset) -> const std::optional<std::vector<u8>>& {
        const auto [at, fresh] = sets.try_emplace(shaderset);
        if (fresh) {
            std::vector<u8> bytes;
            if (fetch(shaderset, bytes)) at->second = std::move(bytes);
        }
        return at->second;
    };
    std::map<std::pair<u64, u32>, bool> feeds;
    const auto vertices_feed = [&](const importers::ShadersetRow& row) {
        const auto element = static_cast<u32>(row.element & 0xFFFFFFFFu);
        const auto [at, fresh] = feeds.try_emplace({row.shaderset, element}, false);
        if (fresh && !layout.empty()) {
            if (const std::optional<std::vector<u8>>& bytes = set_bytes(row.shaderset)) {
                const Result<std::vector<codecs::VertexInputElement>> reads = codecs::vs_input_signature(*bytes, element);
                at->second = reads.has_value() && !codecs::first_missing_input(reads.value(), layout);
            }
        }
        return at->second;
    };

    struct Pending {
        importers::ShadersetRow    row;
        u32                        uses{};
        std::vector<StockTemplate> templates;
    };
    std::map<std::pair<u64, u32>, Pending> by_row;
    const u64 type = material_type_hash();
    std::vector<u8> bytes;
    for (const importers::CatalogMaterial& cm : catalog.materials()) {
        if (!stock(type, cm.material, bytes) || bytes.size() < kMaterialFixedBytes) continue;
        u16 blendmode = 0, mattype = 0;
        u32 flags = 0;
        std::memcpy(&blendmode, bytes.data() + 24, sizeof blendmode);
        std::memcpy(&mattype, bytes.data() + 26, sizeof mattype);
        std::memcpy(&flags, bytes.data() + 28, sizeof flags);
        if (blend ? !draws_blended(mattype, blendmode) : !draws_alpha_tested(mattype, blendmode)) continue;
        const StockTemplate pass{cm.material, mattype, blendmode, flags & ~codecs::kMaterialOverridesTextures};
        for (const importers::CatalogShaderRow& r : cm.rows) {
            if (r.gi_k != level_k && r.gi_k != 0) continue;
            if (vs_gate && !vertices_feed(r.row)) continue;
            Pending& p = by_row[{r.row.shaderset, static_cast<u32>(r.row.element & 0xFFFFFFFFu)}];
            p.row = r.row;
            p.uses += r.levels;
            p.templates.push_back(pass);
        }
    }

    std::unordered_map<u64, std::vector<render::ShaderSetElement>> decoded;
    std::vector<StockMaterial> out;
    for (const auto& [key, p] : by_row) {
        auto found = decoded.find(key.first);
        if (found == decoded.end()) {
            std::vector<render::ShaderSetElement> elements;
            std::string error;
            const std::optional<std::vector<u8>>& set = set_bytes(key.first);
            if (!set || !render::decode_shaderset(*set, elements, error)) elements.clear();
            found = decoded.emplace(key.first, std::move(elements)).first;
        }
        if (key.second >= found->second.size()) continue;
        StockMaterial m = describe(p.row, p.uses, found->second[key.second]);
        if (m.base_input == 0) continue;
        const std::optional<StockTemplate> pass = most_common(p.templates);
        m.blend_template = blend ? pass : std::nullopt;
        m.mask_template = blend ? std::nullopt : pass;
        m.glass_template = blend ? most_common_glass(p.templates) : std::nullopt;
        m.translucent = m.blend_template.has_value();
        m.cutout = m.mask_template.has_value();
        out.push_back(std::move(m));
    }
    std::stable_sort(out.begin(), out.end(), [](const StockMaterial& a, const StockMaterial& b) { return a.uses > b.uses; });
    return out;
}

namespace detail {
bool import_catalog_disabled() noexcept {
    return importers::detail::import_fix_mutant() == importers::detail::ImportFixMutant::NoCatalogCandidates;
}
bool import_shares_texture_resource() noexcept {
    return importers::detail::import_fix_mutant() == importers::detail::ImportFixMutant::SharedTextureResource;
}
}  // namespace detail

std::vector<std::string> material_names(std::span<const StockMaterial> materials, const NameTable& names) {
    std::vector<std::string> out;
    u32 unnamed = 0;
    for (const StockMaterial& m : materials) {
        const std::string_view texture = m.base_texture ? names.lookup(m.base_texture) : std::string_view{};
        const std::string_view set = names.lookup(m.row.shaderset);
        std::string_view model;
        std::size_t      other_models = 0;
        for (u64 id : m.models) {
            const std::string_view name = names.lookup(id);
            if (model.empty() && !name.empty()) model = name;
            else ++other_models;
        }
        if (!texture.empty()) out.emplace_back(texture);
        else if (!model.empty()) {
            std::string name = "Material on " + std::string(model);
            if (other_models > 0) name += " (+" + std::to_string(other_models) + (other_models == 1 ? " model)" : " models)");
            out.push_back(std::move(name));
        } else if (!set.empty()) out.push_back(std::string(set) + " #" + std::to_string(static_cast<u32>(m.row.element & 0xFFFFFFFFu)));
        else out.push_back("Unnamed material " + std::to_string(++unnamed));
    }
    return out;
}

std::string material_hint(const StockMaterial& m) {
    std::string hint = std::to_string(m.layers) + (m.layers == 1 ? " layer" : " layers");
    if (m.base_input == 0) hint += ", no colour texture slot";
    if (m.normal_input != 0) hint += ", normal map";
    if (m.data_input != 0) hint += ", surface data";
    return hint;
}

}  // namespace echo::ui
