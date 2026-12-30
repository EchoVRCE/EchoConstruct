#include <echo/quest/steps_material.hpp>

#include <algorithm>
#include <bit>
#include <set>
#include <tuple>

#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/foundation/work_counters.hpp>

#include "material_look.hpp"
#include "steps_common.hpp"

namespace echo::quest {

namespace {

using codecs::InputRole;
using codecs::ShadersetRowKey;
using detail::IdSubject;
using VertexElements = std::vector<codecs::MeshVertexElement>;

constexpr u16 kOpaqueMainPass = 1u << 3;   // convert_class_bit(main pass, opaque)
constexpr std::string_view kTint = "layer0.basecolor.tint";

u64 material_type() {
    static const u64 hash = detail::family_type_hash("CGMaterialResource");
    return hash;
}

std::string_view role_name(InputRole role) {
    switch (role) {
        case InputRole::Albedo: return "base colour map";
        case InputRole::Normal: return "normal map";
        case InputRole::Surface: return "surface data map";
        case InputRole::Emissive: return "glow map";
        case InputRole::Opacity: return "opacity map";
        default: return "detail map";
    }
}

std::vector<std::string> slot_names(std::span<const std::pair<u64, u64>> inputs) {
    std::vector<std::string> names;
    for (const auto& [input, texture] : inputs)
        names.push_back(std::string(role_name(codecs::shader_input_role(input))) + " (input " + id_name(input, IdKind::Field) + ")");
    return names;
}

Result<std::vector<u8>> fail_with(std::span<const Diagnostic> diags) { return std::vector<Diagnostic>(diags.begin(), diags.end()); }

Result<codecs::MaterialResource> decode_pc_material(u64 material, std::span<const u8> bytes) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(bytes.begin(), bytes.end()), error))
        return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.MATERIAL.DECODE", "not a PC material: " + error, id_name(material, IdKind::Material), std::nullopt, material, IdKind::Material}};
    return reader.resource();
}

std::set<InputRole> roles_of(std::span<const u64> inputs) {
    std::set<InputRole> roles;
    for (const u64 input : inputs)
        if (const InputRole role = codecs::shader_input_role(input); role != InputRole::Unknown) roles.insert(role);
    return roles;
}

const codecs::MatPropHandle* find_handle(const codecs::MaterialResource& m, u64 key) {
    for (const auto& [name, handle] : m.prop_handles)
        if (name == key && handle.valid()) return &handle;
    return nullptr;
}

// The stock value of one property, written into the template's blob when both carry it at the same size.
void copy_property(codecs::MaterialResource& to, const codecs::MaterialResource& from, u64 key) {
    const codecs::MatPropHandle* src = find_handle(from, key);
    const codecs::MatPropHandle* dst = find_handle(to, key);
    if (src == nullptr || dst == nullptr || src->size != dst->size || src->offset % 4 != 0 || dst->offset % 4 != 0) return;
    const std::size_t words = src->size / 4, s = src->offset / 4, d = dst->offset / 4;
    if (s + words > from.properties.size() || d + words > to.properties.size()) return;
    std::copy_n(from.properties.begin() + static_cast<std::ptrdiff_t>(s), words, to.properties.begin() + static_cast<std::ptrdiff_t>(d));
}

const PictureConstants* constants_of(std::span<const ShadersetRowKey> pc_rows, u64 pc_input) {
    for (const ShadersetRowKey& row : pc_rows)
        if (const PictureConstants* c = picture_constants(row, pc_input)) return c;
    return nullptr;
}

std::optional<std::array<f32, 3>> colour_property(const codecs::MaterialResource& m, const std::string& name) {
    const codecs::MatPropHandle* h = find_handle(m, static_cast<u64>(rad_hash(name)));
    if (h == nullptr || h->size < 4 || h->offset / 4 + h->size / 4 > m.properties.size()) return std::nullopt;
    const auto word = [&](std::size_t i) { return std::bit_cast<f32>(m.properties[h->offset / 4 + (h->size >= 12 ? i : 0)]); };
    return std::array<f32, 3>{word(0), word(1), word(2)};
}

// Tint times strength of a glow by the names of the PC shaders without the Quest ones ("layer0_emissive_intensity"); nullopt without them.
std::optional<std::array<f32, 3>> pc_glow_tint(const codecs::MaterialResource& pc, u32 layer) {
    const std::string name = "layer" + std::to_string(layer) + "_emissive_";
    const auto tint = colour_property(pc, name + "tint_color"), strength = colour_property(pc, name + "intensity");
    if (!tint && !strength) return std::nullopt;
    std::array<f32, 3> out = tint.value_or(std::array<f32, 3>{1, 1, 1});
    if (strength)
        for (std::size_t i = 0; i < 3; ++i) out[i] *= (*strength)[i];
    return out;
}

// The template keeps no colour, strength, scroll or fade of its own: the PC value where the PC material has one, else
// neutral, then what the PC shader itself does to each picture shown.
void set_constants(codecs::MaterialResource& to, const codecs::MaterialResource& pc, const MaterialDecision& d) {
    const auto set = [&](const codecs::MatPropHandle& handle, std::array<f32, 4> value) {
        const std::size_t first = handle.offset / 4, words = handle.size / 4;
        if (!handle.valid() || words > value.size() || first + words > to.properties.size()) return;
        for (std::size_t i = 0; i < words; ++i) to.properties[first + i] = std::bit_cast<u32>(value[i]);
    };
    for (const auto& [key, handle] : to.prop_handles) {
        if (const std::optional<f32> value = neutral_constant(key)) set(handle, {*value, *value, *value, *value});
        copy_property(to, pc, key);
    }
    std::vector<ShadersetRowKey> pc_rows;
    for (const auto& [pc_row, quest_row] : d.rows) pc_rows.push_back(pc_row);
    for (const ShownPicture& p : d.pictures)
        if (const PictureConstants* constants = p.pc_input != 0 ? constants_of(pc_rows, p.pc_input) : nullptr)
            for (const auto& [key, value] : slot_properties(p.input, *constants))
                if (const codecs::MatPropHandle* handle = find_handle(to, key)) {
                    const bool colour = codecs::shader_input_role(p.input) == InputRole::Emissive && handle->size >= 12;
                    const std::array<f32, 3> tint = colour ? d.glow_tint : std::array<f32, 3>{1, 1, 1};
                    set(*handle, {value[0] * tint[0], value[1] * tint[1], value[2] * tint[2], 1.f});
                }
    for (const ShownPicture& p : d.pictures) {
        const std::optional<PictureSlot> from = picture_slot(p.pc_input), slot = picture_slot(p.input);
        if (p.cut_by != 0) continue;
        if (!from || !slot || from->kind != PictureKind::Glow || slot->kind != PictureKind::Glow || constants_of(pc_rows, p.pc_input) != nullptr) continue;
        const codecs::MatPropHandle* handle = find_handle(to, static_cast<u64>(rad_hash("layer" + std::to_string(slot->layer) + ".emissive.tint")));
        if (const auto tint = pc_glow_tint(pc, from->layer); tint && handle != nullptr) set(*handle, {(*tint)[0], (*tint)[1], (*tint)[2], 1.f});
    }
    const auto write = [&](const std::string& name, std::array<f32, 3> value) {
        if (const codecs::MatPropHandle* handle = find_handle(to, static_cast<u64>(rad_hash(name)))) set(*handle, {value[0], value[1], value[2], 1.f});
    };
    for (const ShownPicture& p : d.pictures) {
        const std::optional<PictureSlot> from = picture_slot(p.pc_input), slot = picture_slot(p.input);
        if (p.cut_by == 0 || !from || !slot) continue;
        const std::string pc_layer = "layer" + std::to_string(from->layer) + ".", layer = "layer" + std::to_string(slot->layer) + ".";
        const auto value = [&](const std::string& name) { return colour_property(pc, name).value_or(std::array<f32, 3>{1, 1, 1}); };
        const PictureConstants* constants = constants_of(pc_rows, p.pc_input);
        const PictureConstants* mask = constants_of(pc_rows, p.cut_by);
        const std::array<f32, 3> strength = value(pc_layer + "emissive.intensity");
        const std::array<f32, 3> look = constants != nullptr ? constants->look : pc_glow_tint(pc, from->layer).value_or(value(pc_layer + "emissive.tint"));
        std::array<f32, 3> tint{};
        for (std::size_t i = 0; i < 3; ++i) tint[i] = p.glow[i] * look[i] * (constants != nullptr ? 1.f : strength[i]) * d.glow_tint[i];
        write(layer + "emissive.tint", tint);
        write(layer + "emissive.intensity", {1, 1, 1});
        for (const auto& [axis, name] : {std::pair{0, "uscale"}, std::pair{1, "vscale"}}) {
            const std::string of_layer = std::string("uvtransform.") + name;
            const f32 own = value(layer + of_layer)[0];
            const f32 scale = mask != nullptr ? mask->scale[axis] : value(pc_layer + of_layer)[0] * value(pc_layer + "layerblend.mask" + of_layer)[0];
            if (own != 0) write(layer + "emissive." + of_layer, {scale / own, 0, 0});
        }
    }
    if (d.glow_strength != 1.f)
        for (const char* name : {"layer0.emissive.tint", "layer1.emissive.tint", "layer2.emissive.tint", "layer3.emissive.tint", "layer0.rimlighting.tint"})
            if (const auto tint = colour_property(to, name)) write(name, {(*tint)[0] * d.glow_strength, (*tint)[1] * d.glow_strength, (*tint)[2] * d.glow_strength});
    if (d.opacity != 1.f)
        for (const char* name : {"opacityscale", "layer0.opacity.scale"})
            if (const codecs::MatPropHandle* handle = find_handle(to, static_cast<u64>(rad_hash(name)))) {
                const f32 own = std::bit_cast<f32>(to.properties[handle->offset / 4]);
                set(*handle, {own * d.opacity, 0, 0, 0});
                break;
            }
}

// CSkinningFeature::InitializeMaterials (libr15 0x195321c) ends the level's load when a skeleton animates a property the
// material lacks. The Quest shader reads none of those added here: they only have to be there, behind the ones it does read.
void add_missing_properties(codecs::MaterialResource& to, const codecs::MaterialResource& pc) {
    for (const auto& [key, own] : pc.prop_handles) {
        const std::size_t first = own.offset / 4, words = own.size / 4;
        if (!own.valid() || own.offset % 4 != 0 || first + words > pc.properties.size() || find_handle(to, key) != nullptr) continue;
        if (words > 1) to.properties.resize((to.properties.size() + 3) / 4 * 4);
        codecs::MatPropHandle added = own;
        added.offset = static_cast<u32>(to.properties.size() * 4);
        const auto from = pc.properties.begin() + static_cast<std::ptrdiff_t>(first);
        to.properties.insert(to.properties.end(), from, from + static_cast<std::ptrdiff_t>(words));
        const auto signed_key = [](const auto& entry) { return static_cast<i64>(entry.first); };   // the game's search order
        const auto at = std::ranges::lower_bound(to.prop_handles, static_cast<i64>(key), {}, signed_key);
        if (at != to.prop_handles.end() && at->first == key) at->second = added;
        else to.prop_handles.insert(at, {key, added});
    }
}

bool same_input(const codecs::MeshVertexElement& a, const codecs::MeshVertexElement& b) { return a.usage == b.usage && a.usage_index == b.usage_index; }

bool vs_gate_passes(const MaterialStepInputs& in, const ShadersetRowKey& row, std::span<const VertexElements> draws) {
    if (draws.empty()) return true;
    if (const Result<std::vector<codecs::VertexInputElement>> reads = in.vs_inputs(row); reads.ok())
        return std::ranges::none_of(draws, [&](const VertexElements& d) { return codecs::first_missing_input(reads.value(), d).has_value(); });
    const std::span<const codecs::MeshVertexElement> needs = in.quest_elements ? in.quest_elements(row) : std::span<const codecs::MeshVertexElement>{};
    if (needs.empty()) return false;
    return std::ranges::all_of(draws, [&](const VertexElements& d) {
        return std::ranges::all_of(needs, [&](const codecs::MeshVertexElement& n) {
            return std::ranges::any_of(d, [&](const codecs::MeshVertexElement& e) { return same_input(e, n) && e.components >= n.components && e.type == n.type; });
        });
    });
}

// One PC row a material draws with, and the vertex layouts of the meshes on it.
struct PcRow {
    ShadersetRowKey             row;
    std::optional<DrawSite>     site;
    bool                        lit{};
    std::optional<bool>         instanced;
    std::vector<VertexElements> layouts;
};

std::optional<DrawSite> site_of(const MaterialStepInputs& in, const ShadersetRowKey& row) { return in.site_of ? std::optional(in.site_of(row.shaderset)) : std::nullopt; }
bool reads_baked_light(const MaterialStepInputs& in, const ShadersetRowKey& row, platform::Platform p) { return in.baked_light && in.baked_light(row, p); }
std::optional<bool> reads_instances(const MaterialStepInputs& in, const ShadersetRowKey& row, platform::Platform p) { return in.instanced ? in.instanced(row, p) : std::nullopt; }

PcRow pc_row_of(const MaterialStepInputs& in, const ShadersetRowKey& row, std::optional<DrawSite> site) {
    return {row, site, reads_baked_light(in, row, platform::Platform::Win10), reads_instances(in, row, platform::Platform::Win10), {}};
}

// Do the Quest row and the PC row both draw placed models, or neither? The site can't tell: one set holds rows for a level's
// models and for its scene.
bool same_instancing(const MaterialStepInputs& in, const PcRow& pc, const ShadersetRowKey& quest) {
    const std::optional<bool> on_quest = reads_instances(in, quest, platform::Platform::Android);
    return !pc.instanced || !on_quest || *pc.instanced == *on_quest;
}
bool same_place(const MaterialStepInputs& in, const PcRow& pc, const ShadersetRowKey& quest) { return site_of(in, quest) == pc.site && same_instancing(in, pc, quest); }

// For a PC row no stand-in covers: a row of the picked material the game can draw there, or else of any material.
ShadersetRowKey fallback_row(const MaterialStepInputs& in, const PcRow& pc, const QuestMaterialCandidate& pick) {
    const auto works = [&](const ShadersetRowKey& r) { return same_instancing(in, pc, r); };
    if (works(pick.row)) return pick.row;
    if (const auto own = std::ranges::find_if(pick.rows, works); own != pick.rows.end()) return *own;
    for (const QuestMaterialCandidate& c : in.capability->candidates())
        if (const auto row = std::ranges::find_if(c.rows, [&](const ShadersetRowKey& r) { return same_place(in, pc, r); }); row != c.rows.end()) return *row;
    return pick.row;
}

// In one order whatever the level, since a map's levels must give a material they share the same bytes.
std::vector<PcRow> pc_rows_of(std::span<const codecs::DrawVertexLayout> draws, const MaterialStepInputs& in) {
    std::vector<PcRow> rows;
    const auto same_layout = [](const VertexElements& a, const VertexElements& b) {
        return std::ranges::equal(a, b, [](const auto& x, const auto& y) { return same_input(x, y) && x.components == y.components && x.type == y.type; });
    };
    for (const codecs::DrawVertexLayout& d : draws) {
        auto at = std::ranges::find(rows, d.row, &PcRow::row);
        if (at == rows.end()) at = rows.insert(rows.end(), pc_row_of(in, d.row, site_of(in, d.row)));
        if (std::ranges::none_of(at->layouts, [&](const VertexElements& l) { return same_layout(l, d.elements); })) at->layouts.push_back(d.elements);
    }
    std::ranges::sort(rows, {}, [](const PcRow& r) { return std::make_tuple(r.site, r.row.shaderset, r.row.element); });
    return rows;
}

// What the PC material draws with: its own textures, and its rows' (the first row's first) for every input it leaves alone.
// A shader that glows by a number and not a picture gets a white glow picture, which set_constants tints with the number.
std::vector<TextureBinding> textures_drawn(const codecs::MaterialResource& stock, std::span<const ShadersetRowKey> rows, const MaterialStepInputs& in) {
    static const TextureBinding kPlainGlow{static_cast<u64>(rad_hash("layer0_emissive_map")), static_cast<u64>(rad_hash("common_white"))};
    std::vector<TextureBinding> out = stock.texture_bindings;
    if (in.reads_picture && !rows.empty())
        std::erase_if(out, [&](const TextureBinding& b) { return std::ranges::none_of(rows, [&](const ShadersetRowKey& row) { return in.reads_picture(row, b.first); }); });
    std::unordered_set<u64> bound;
    for (const TextureBinding& b : out) bound.insert(b.first);
    if (in.row_textures)
        for (const ShadersetRowKey& row : rows)
            for (const TextureBinding& b : in.row_textures(row))
                if (bound.insert(b.first).second) out.push_back(b);
    if (!bound.contains(kPlainGlow.first) && constants_of(rows, kPlainGlow.first) != nullptr) out.push_back(kPlainGlow);
    return out;
}

struct StandIn {
    const QuestMaterialCandidate* candidate{};
    std::vector<ShadersetRowKey>  rows;   // one per PC row
};

// The pictures a stand-in shows with these rows, lowest layer first.
std::vector<u64> pictures_shown(const QuestMaterialCandidate& c, std::span<const ShadersetRowKey> rows, const MaterialStepInputs& in) {
    std::vector<u64> shown;
    if (!in.quest_pictures) shown = c.inputs;
    else
        for (const ShadersetRowKey& row : rows) {
            const std::span<const u64> pictures = in.quest_pictures(row);
            shown.insert(shown.end(), pictures.begin(), pictures.end());
        }
    const auto order = [](u64 input) {
        const std::optional<PictureSlot> slot = picture_slot(input);
        return std::make_pair(slot ? slot->layer : ~0u, input);
    };
    std::ranges::sort(shown, {}, order);
    shown.erase(std::unique(shown.begin(), shown.end()), shown.end());
    return shown;
}

struct Pictures {
    std::vector<ShownPicture>   shown;   // one per input the stand-in shows
    std::vector<TextureBinding> lost;    // PC pictures no input shows
};

// Each PC picture goes to its own input, else to the lowest layer's free input of its role; a picture of an upper layer
// stays in its layer, since below it would cover the whole surface; a glow only adds, so its picture may go below, unless it is
// one colour that the mask cuts to shape: then the mask is the glow picture, in that colour. A stand-in without a base
// colour glows instead, so it shows the PC colour there when the PC material has no glow. Everything left is neutral.
Pictures place_pictures(std::span<const u64> shown, std::span<const TextureBinding> pc, std::span<const ShadersetRowKey> pc_rows, const MaterialStepInputs& in) {
    std::map<u64, TextureBinding> of;   // by input the stand-in shows
    std::set<u64> placed;
    const auto put = [&](u64 input, const TextureBinding& from) {
        of[input] = from;
        placed.insert(from.first);
    };
    const auto slot_of = [](u64 input) { return picture_slot(input).value_or(PictureSlot{}); };
    // shader_input_role knows the lowest layer's colour only. How strongly PC mixes in an upper layer's albedo_map is not
    // known (a few percent on the dyson walls), so that one stays out.
    static const std::array<u64, 3> kFaintLayers{static_cast<u64>(rad_hash("layer1_albedo_map")), static_cast<u64>(rad_hash("layer2_albedo_map")),
                                                 static_cast<u64>(rad_hash("layer3_albedo_map"))};
    const auto role_of = [&](u64 input) {
        const bool colour = slot_of(input).kind == PictureKind::Colour && std::ranges::find(kFaintLayers, input) == kFaintLayers.end();
        return colour ? InputRole::Albedo : codecs::shader_input_role(input);
    };
    const auto mask_of = [&](u32 layer) {
        return std::ranges::find_if(pc, [&](const TextureBinding& b) { return slot_of(b.first).kind == PictureKind::Mask && slot_of(b.first).layer == layer; });
    };
    const bool has_colour = std::ranges::any_of(pc, [](const TextureBinding& b) { return codecs::shader_input_role(b.first) == InputRole::Albedo; });
    static const u64 kWhite = static_cast<u64>(rad_hash("common_white"));
    const auto first_of = [&](InputRole role, std::optional<u32> in_layer) {
        const TextureBinding* best = nullptr;
        for (const TextureBinding& b : pc) {
            const u32 layer = slot_of(b.first).layer;
            if (role_of(b.first) != role || placed.contains(b.first)) continue;
            const bool needs_mask = layer != 0 && has_colour && mask_of(layer) != pc.end() && (role != InputRole::Emissive || b.second == kWhite || (in.one_colour && in.one_colour(b.second)));
            if (layer != in_layer && ((in_layer && *in_layer != 0) || needs_mask)) continue;
            if (best == nullptr || layer < slot_of(best->first).layer) best = &b;
        }
        return best;
    };
    for (const u64 input : shown)
        if (const auto same = std::ranges::find(pc, input, &TextureBinding::first); same != pc.end() && slot_of(input).kind != PictureKind::Mask) put(input, *same);
    for (const u64 input : shown) {
        const InputRole role = role_of(input);
        if (role == InputRole::Unknown || of.contains(input)) continue;
        if (const TextureBinding* from = first_of(role, slot_of(input).layer)) put(input, *from);
    }
    for (const u64 input : shown) {
        const PictureSlot slot = slot_of(input);
        const auto mask = mask_of(slot.layer);
        if (slot.kind != PictureKind::Mask || mask == pc.end()) continue;
        const auto in_layer = [&](const auto& p) { return slot_of(p.first).layer == slot.layer && slot_of(p.first).kind != PictureKind::Other; };
        const PictureConstants* constants = constants_of(pc_rows, mask->first);
        const bool plain_layer = constants != nullptr && constants->fill != std::array<f32, 3>{};
        if (plain_layer || std::ranges::any_of(of, in_layer)) put(input, *mask);
    }
    const auto free_glow = std::ranges::find_if(shown, [&](u64 i) { return codecs::shader_input_role(i) == InputRole::Emissive && !of.contains(i); });
    std::optional<ShownPicture> cut_glow;
    if (free_glow != shown.end() && in.mean_colour && has_colour)
        for (const TextureBinding& b : pc) {
            const auto mask = mask_of(slot_of(b.first).layer);
            if (cut_glow || slot_of(b.first).kind != PictureKind::Glow || b.second == slot_of(b.first).neutral || slot_of(b.first).layer == 0 || placed.contains(b.first)
                || mask == pc.end() || !(b.second == kWhite || (in.one_colour && in.one_colour(b.second)))) continue;
            const auto colour = in.mean_colour(b.second), shape = in.mean_colour(mask->second);
            if (!colour || !shape || std::ranges::max(*shape) - std::ranges::min(*shape) > .05f) continue;   // a mask in the red channel alone can't glow
            placed.insert(b.first);
            cut_glow = ShownPicture{*free_glow, mask->second, b.first, mask->first, *colour};
        }
    const bool shows_picture = std::ranges::any_of(of, [](const auto& p) {
        const InputRole role = codecs::shader_input_role(p.first);
        return role == InputRole::Albedo || role == InputRole::Emissive;
    });
    if (const TextureBinding* colour = first_of(InputRole::Albedo, std::nullopt); colour != nullptr && !shows_picture && free_glow != shown.end() && !cut_glow) put(*free_glow, *colour);

    static const u64 kBlack = static_cast<u64>(rad_hash("common_black"));
    Pictures out;
    for (const u64 input : shown) {
        if (cut_glow && cut_glow->input == input) {
            out.shown.push_back(*cut_glow);
            continue;
        }
        const auto at = of.find(input);
        const std::optional<PictureSlot> slot = picture_slot(input);
        const bool black = !slot || (!has_colour && slot->kind == PictureKind::Colour && slot->layer == 0);   // a PC surface without a colour picture is black
        out.shown.push_back(at != of.end() ? ShownPicture{input, at->second.second, at->second.first} : ShownPicture{input, black ? kBlack : slot->neutral, 0});
    }
    for (const TextureBinding& b : pc)
        if (!placed.contains(b.first)) out.lost.push_back(b);
    return out;
}

bool plain(const QuestMaterialCandidate& c) { return c.convert_class == kOpaqueMainPass && c.tint && roles_of(c.inputs).contains(InputRole::Albedo); }
DrawState state_of(const QuestMaterialCandidate& c) { return {c.material_type, c.blend_mode}; }

// Can the material colour the glow picture of this input? A white one has no colour of its own.
bool tints_glow(const QuestMaterialCandidate& c, u64 input) {
    const std::optional<PictureSlot> slot = picture_slot(input);
    return slot && c.properties.contains(static_cast<u64>(rad_hash("layer" + std::to_string(slot->layer) + ".emissive.tint")));
}

// The constants that move a picture of the PC material, by their Quest names.
std::set<u64> scrolls_of(const codecs::MaterialResource& pc, std::span<const TextureBinding> textures, std::span<const ShadersetRowKey> pc_rows) {
    std::set<u64> out;
    for (const auto& [input, texture] : textures) {
        const std::optional<PictureSlot> slot = picture_slot(input);
        if (!slot || texture == slot->neutral || slot->kind == PictureKind::Other || slot->kind == PictureKind::Mask) continue;
        const std::string layer = "layer" + std::to_string(slot->layer) + ".";
        const u64 own = static_cast<u64>(rad_hash(layer + (slot->kind == PictureKind::Glow ? "emissive." : "basecolor.") + "uvtransform.scrollspeed"));
        for (const u64 key : {own, static_cast<u64>(rad_hash(layer + "uvtransform.scrollspeed"))})
            if (const codecs::MatPropHandle* h = find_handle(pc, key); h != nullptr && h->offset / 4 < pc.properties.size() && std::bit_cast<f32>(pc.properties[h->offset / 4]) != 0) out.insert(key);
        if (const PictureConstants* constants = constants_of(pc_rows, input); constants != nullptr && constants->scroll != 0) out.insert(own);
    }
    return out;
}

bool is_flow(const ShownPicture& p) {
    static const u64 kNoFlow = static_cast<u64>(rad_hash("common_flw"));
    const std::optional<PictureSlot> slot = picture_slot(p.input);
    return slot && slot->neutral == kNoFlow && p.pc_input != 0 && p.texture != kNoFlow;
}

// Does the PC surface glow brighter than its colour can look, as a light strip does? Dots painted on a plastic wall don't.
bool mostly_glow(const codecs::MaterialResource& pc, std::span<const TextureBinding> textures, std::span<const ShadersetRowKey> pc_rows, const MaterialStepInputs& in) {
    if (!in.mean_colour) return false;
    std::map<u32, f32> covers;   // how much of the surface an upper layer covers
    for (const auto& [input, texture] : textures)
        if (const auto slot = picture_slot(input); slot && slot->kind == PictureKind::Mask)
            if (const auto mean = in.mean_colour(texture)) covers[slot->layer] = (*mean)[0];
    f32 glow = 0, colour = 0;
    for (const auto& [input, texture] : textures) {
        const std::optional<PictureSlot> slot = picture_slot(input);
        if (!slot || (slot->kind != PictureKind::Glow && slot->kind != PictureKind::Colour) || (slot->kind == PictureKind::Glow && texture == slot->neutral)) continue;
        const auto mean = in.mean_colour(texture);
        if (!mean) continue;
        const PictureConstants* constants = constants_of(pc_rows, input);
        std::array<f32, 3> tint = constants != nullptr ? constants->look : std::array<f32, 3>{1, 1, 1};
        if (slot->kind == PictureKind::Glow && constants == nullptr) tint = pc_glow_tint(pc, slot->layer).value_or(tint);
        const f32 cover = covers.contains(slot->layer) ? covers.at(slot->layer) : 1.f;
        const f32 light = std::max({(*mean)[0] * tint[0], (*mean)[1] * tint[1], (*mean)[2] * tint[2]}) * cover;
        if (slot->kind == PictureKind::Glow) glow += light;
        else if (slot->layer == 0) colour = light;
    }
    return glow > colour;
}

// How much a PC surface covers, by its opacity picture and that picture's strength; 1 without one.
f32 pc_opacity(const codecs::MaterialResource& pc, std::span<const TextureBinding> textures, const MaterialStepInputs& in) {
    static const u64 kOpacity = static_cast<u64>(rad_hash("layer0_opacity_map"));
    const auto picture = std::ranges::find(textures, kOpacity, &TextureBinding::first);
    if (picture == textures.end()) return 1.f;
    const auto mean = in.mean_colour ? in.mean_colour(picture->second) : std::nullopt;
    const auto number = [&](const std::string& name) { return colour_property(pc, name).value_or(std::array<f32, 3>{1, 1, 1})[0]; };
    return std::clamp((mean ? std::ranges::max(*mean) : 1.f) * number("layer0.opacity.scale"), 0.f, 1.f);
}

// A glow that covers little of what is behind it looks like one that adds, which is how the Quest game draws its goal shields.
bool faint_glow(const codecs::MaterialResource& pc, std::span<const TextureBinding> textures, const MaterialStepInputs& in) {
    const bool coloured = std::ranges::any_of(textures, [](const TextureBinding& b) { return codecs::shader_input_role(b.first) == InputRole::Albedo; });
    return blend_look(pc.blend_mode) == BlendLook::Covers && !coloured && pc_opacity(pc, textures, in) < .5f;
}

// The Quest-capable stock material a converted material becomes. It has, for every PC row, a row built for the same place
// whose vertex shader the row's meshes satisfy, of its own or of a material with the same constants. Then, in this order: no
// picture of its own that can't be replaced; no light map where the PC mesh has none, which would show it black; the glow
// of a see-through one or of a light strip, which is most of its look; a base colour map when the PC one shows one (without it walls turn flat,
// which is worse than losing baked light); solid, cut out or see-through as the PC one; no tint on what is behind it that the PC one lacks; its glow; its moving pictures; the way
// it mixes with what is behind it; the rows that read baked light as the PC ones do; the fewest bump maps, which cost more
// memory than they show; the most colours, glows and layers carried; the fewest slots left plain; the fewest borrowed rows;
// the row more candidates draw with; the lower row; the lower key.
StandIn nearest_candidate(u64 material, const codecs::MaterialResource& stock, std::span<const TextureBinding> textures, std::span<const PcRow> pc_rows, const MaterialStepInputs& in,
                          bool gate, const std::function<bool(const QuestMaterialCandidate&)>& eligible) {
    const u16 blend_mode = stock.blend_mode;
    std::vector<u64> stock_inputs;
    for (const TextureBinding& b : textures) stock_inputs.push_back(b.first);
    const std::set<InputRole> wanted = roles_of(stock_inputs);
    const bool faint = faint_glow(stock, textures, in);
    const auto blends_alike = [&](const QuestMaterialCandidate& c) {
        const BlendLook pc = blend_look(blend_mode), quest = blend_look(c.blend_mode);
        if (faint) return quest == BlendLook::Adds ? 2 : quest == BlendLook::Covers ? 1 : 0;
        if (pc == quest) return 2;
        const BlendLook without_filter = wanted.contains(InputRole::Albedo) ? BlendLook::Covers : BlendLook::Adds;
        return pc == BlendLook::AddsAndFilters && quest == without_filter ? 1 : 0;
    };
    std::vector<ShadersetRowKey> pc_keys;
    for (const PcRow& r : pc_rows) pc_keys.push_back(r.row);
    std::map<std::tuple<u64, u32, std::size_t>, bool> passed;
    const auto fits = [&](const ShadersetRowKey& row, std::size_t pc) {
        const auto [at, fresh] = passed.try_emplace({row.shaderset, row.element, pc});
        if (fresh) at->second = same_place(in, pc_rows[pc], row) && (!gate || vs_gate_passes(in, row, pc_rows[pc].layouts));
        return at->second;
    };
    const std::set<u64> scrolls = scrolls_of(stock, textures, pc_keys);
    const Surface       surface = surface_of({stock.material_type, blend_mode});
    const bool          glow_leads = surface == Surface::SeeThrough || mostly_glow(stock, textures, pc_keys, in);

    static const u64 kWhite = static_cast<u64>(rad_hash("common_white"));
    static const u64 kMissing = static_cast<u64>(rad_hash("missing"));   // the game's flat sign for a lost material
    StandIn best;
    std::tuple<bool, bool, bool, bool, bool, bool, bool, bool, int, std::size_t, std::ptrdiff_t, std::size_t, std::ptrdiff_t, std::ptrdiff_t, std::size_t> best_score;
    for (const QuestMaterialCandidate& c : in.capability->candidates()) {
        if (c.material == material || c.material == kMissing || !eligible(c)) continue;
        StandIn made{&c, {}};
        std::size_t lit = 0;
        bool black = false;
        std::ptrdiff_t borrowed = 0;
        for (std::size_t pc = 0; pc < pc_rows.size(); ++pc) {
            const ShadersetRowKey* row = nullptr;
            bool row_lit = false;
            const auto search = [&](std::span<const ShadersetRowKey> rows) {
                for (const ShadersetRowKey& r : rows) {
                    if (row_lit) break;
                    if (!fits(r, pc)) continue;
                    const bool same_light = reads_baked_light(in, r, platform::Platform::Android) == pc_rows[pc].lit;
                    if (row == nullptr || same_light) row = &r;
                    row_lit = same_light;
                }
            };
            search(c.rows);
            if (row == nullptr) {
                search(c.sibling_rows);
                ++borrowed;
            }
            if (row == nullptr) break;
            made.rows.push_back(*row);
            lit += row_lit;
            black |= !row_lit && !pc_rows[pc].lit;
        }
        if (made.rows.size() != pc_rows.size()) continue;
        const std::vector<u64> shown = pictures_shown(c, made.rows, in);
        const bool replaceable = std::ranges::all_of(shown, [&](u64 i) { return picture_slot(i) || std::ranges::find(stock_inputs, i) != stock_inputs.end(); });
        std::size_t carried = 0;
        bool        glows = false;
        bool        moves = std::ranges::any_of(scrolls, [&](u64 key) { return c.properties.contains(key); });
        std::ptrdiff_t plain_slots = 0, bumps = 0;
        for (const ShownPicture& p : place_pictures(shown, textures, pc_keys, in).shown) {
            const InputRole role = codecs::shader_input_role(p.input);
            const bool is_bump = role == InputRole::Normal || role == InputRole::Surface;
            bumps += is_bump;
            plain_slots += p.pc_input == 0;
            carried += p.pc_input != 0 && !is_bump;
            moves |= is_flow(p);
            const std::optional<PictureSlot> slot = picture_slot(p.input);
            const bool needs_tint = p.cut_by != 0 || (p.texture == kWhite && constants_of(pc_keys, p.pc_input) != nullptr);
            const std::optional<PictureSlot> from = picture_slot(p.pc_input);
            const bool is_light = from && (from->kind == PictureKind::Glow || blend_look(blend_mode) == BlendLook::Adds);   // a colour shown as glow is none
            glows |= is_light && slot && slot->kind == PictureKind::Glow && p.texture != slot->neutral && (!needs_tint || tints_glow(c, p.input));
        }
        const bool filters_alike = blend_look(c.blend_mode) != BlendLook::AddsAndFilters || blend_look(blend_mode) == BlendLook::AddsAndFilters;
        const bool keeps_colour = !wanted.contains(InputRole::Albedo) || roles_of(shown).contains(InputRole::Albedo);
        const std::tuple score{replaceable, !black, glow_leads && glows, keeps_colour, surface == surface_of(state_of(c)), filters_alike, glows, moves, blends_alike(c), lit,
                               -bumps, carried, -plain_slots, -borrowed, in.capability->row_materials(made.rows.front())};
        const auto key = [](const StandIn& s) { return std::make_pair(s.rows.front().shaderset, s.rows.front().element); };
        if (best.candidate != nullptr && (score < best_score || (score == best_score && key(made) >= key(best)))) continue;
        best = std::move(made);
        best_score = score;
    }
    return best;
}

constexpr u32 kTwoSided = 1, kOverridesPictures = 0x200;   // MaterialResource::flags

// Every picture the shader shows is named by the material, so no default of the shader or the template is left.
void bind_pictures(codecs::MaterialResource& to, std::span<const ShownPicture> pictures) {
    std::map<i64, u64> bindings;   // the engine searches them by the signed key
    for (const auto& [input, texture] : to.texture_bindings) {
        const std::optional<PictureSlot> slot = picture_slot(input);
        bindings[static_cast<i64>(input)] = slot ? slot->neutral : texture;
    }
    for (const ShownPicture& p : pictures) bindings[static_cast<i64>(p.input)] = p.texture;
    to.texture_bindings.clear();
    for (const auto& [input, texture] : bindings) to.texture_bindings.emplace_back(static_cast<u64>(input), texture);
    if (!bindings.empty()) to.flags |= kOverridesPictures;
}

std::string listed(const std::vector<std::string>& names) {
    std::string text;
    for (const std::string& name : names) text += (text.empty() ? "" : ", ") + name;
    return text;
}

class MaterialRule final : public StepRule {
public:
    MaterialRule(MaterialStepInputs inputs, std::string subject) : in_(std::move(inputs)), subject_(std::move(subject)) {}

    Family family() const noexcept override { return Family::F6; }

    bool same(const EmitRow& row, const EmitContext&) const override {
        if (row.type != material_type()) return true;
        const Result<MaterialDecision> d = decide_material(row.name, row.bytes, in_);
        return d.ok() && d.value().outcome == MaterialOutcome::Same;
    }

    Status apply_same(EmitGroup& group, const EmitContext&) const override {
        for (EmitRow& row : group) {
            if (row.type != material_type()) continue;
            if (Status s = write(row, nullptr); !s.ok()) return s;
        }
        return {};
    }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        for (std::size_t i = 0, given = group.size(); i < given; ++i) {
            if (group[i].type != material_type()) continue;
            const EmitRow pc = group[i];
            if (Status s = write(group[i], &report); !s.ok()) return s;
            if (Status s = write_scene_copy(pc, group); !s.ok()) return s;
        }
        return Status{};
    }

    Status drop(EmitGroup&, const EmitContext&, ConversionReport&) const override { return detail::no_dropped_step(Family::F6, subject_); }

private:
    Status write(EmitRow& row, ConversionReport* report) const {
        Result<MaterialDecision> decided = decide_material(row.name, row.bytes, in_);
        if (!decided.ok()) return Status(std::vector<Diagnostic>(decided.diagnostics().begin(), decided.diagnostics().end()));
        MaterialDecision& d = decided.value();
        Result<std::vector<u8>> bytes = quest_material_bytes(row.bytes, d, in_);
        if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        if (d.outcome != MaterialOutcome::Same) {
            if (report == nullptr) return detail::blocking("QUEST.EMIT.STEP_ORDER", "a converted material reached the (a) writer", subject_);
            const std::string original = id_name(row.name, IdKind::Material) + (d.original.shaderset != 0 ? "" : " (no model draws it)");
            const std::string code = d.outcome == MaterialOutcome::Nearest ? "QS.MAT.NEAREST" : "QS.MAT.FALLBACK";
            std::string reason = pictures_text(d);
            if (d.outcome == MaterialOutcome::Fallback) reason += left_out_of_flash(row.name);
            ConversionEntry e = detail::make_entry(code, Family::F6, subject_, row, original, id_name(d.template_material, IdKind::Material),
                                                   std::move(reason), false);
            if (Status s = report->add(std::move(e)); !s.ok()) return s;
        }
        row.bytes = std::move(bytes.value());
        if (in_.decisions != nullptr) in_.decisions->push_back(std::move(d));
        return {};
    }

    Status write_scene_copy(const EmitRow& pc, EmitGroup& group) const {
        const Result<MaterialDecision> wall = decide_material(pc.name, pc.bytes, in_);
        if (!wall.ok() || wall.value().scene_copy == 0) return {};
        Result<MaterialDecision> scene = decide_scene_copy(pc.name, pc.bytes, in_);
        if (!scene.ok()) return Status(std::vector<Diagnostic>(scene.diagnostics().begin(), scene.diagnostics().end()));
        Result<std::vector<u8>> bytes = quest_material_bytes(pc.bytes, scene.value(), in_);
        if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        group.push_back(EmitRow{pc.type, scene.value().material, std::move(bytes.value())});
        if (in_.decisions != nullptr) in_.decisions->push_back(std::move(scene.value()));
        return {};
    }

    // The common Quest material has no glow, so a script's colour writes on it show nothing (GOALFLASH-V3 §17.3).
    std::string left_out_of_flash(u64 material) const {
        if (perf::mutant("quest-flash-objects-kept")) return {};
        std::string names;
        for (const ScriptObjectRow& o : in_.script_objects) {
            if (o.material == material) names += (names.empty() ? "" : ", ") + o.name;
        }
        if (names.empty()) return {};
        return "; left out of the goal flash on Quest, as this material has no Quest version: " + names;
    }

    MaterialStepInputs in_;
    std::string        subject_;
};

}  // namespace

QuestMaterialCapability::QuestMaterialCapability(std::unordered_set<u64> quest_shadersets, std::span<const StockMaterialUse> stock)
    : shadersets_(std::move(quest_shadersets)) {
    for (const StockMaterialUse& use : stock) {
        if (use.draws.empty()) continue;
        if (!std::ranges::all_of(use.draws, [&](const codecs::DrawVertexLayout& d) { return shadersets_.contains(d.row.shaderset); })) continue;
        Result<codecs::MaterialResource> m = decode_pc_material(use.material, use.bytes);
        if (!m.ok()) continue;
        QuestMaterialCandidate c;
        c.material = use.material;
        c.row = use.draws.front().row;
        for (const codecs::DrawVertexLayout& d : use.draws) {
            c.shadersets.push_back(d.row.shaderset);
            if (std::ranges::find(c.rows, d.row) == c.rows.end()) c.rows.push_back(d.row);
        }
        std::ranges::sort(c.shadersets);
        c.shadersets.erase(std::unique(c.shadersets.begin(), c.shadersets.end()), c.shadersets.end());
        c.convert_class = codecs::convert_class_bit(m.value().material_type, m.value().blend_mode);
        c.material_type = m.value().material_type;
        c.blend_mode = m.value().blend_mode;
        for (const auto& [name, handle] : m.value().prop_handles)
            if (handle.valid()) c.properties.emplace(name, handle);
        for (const auto& b : m.value().texture_bindings) c.inputs.push_back(b.first);
        c.tint = find_handle(m.value(), static_cast<u64>(rad_hash(kTint))) != nullptr;
        c.bytes.assign(use.bytes.begin(), use.bytes.end());
        candidates_.push_back(std::move(c));
    }
    std::ranges::sort(candidates_, {}, &QuestMaterialCandidate::material);
    index();
}

void QuestMaterialCapability::index() {
    row_counts_.clear();
    for (const QuestMaterialCandidate& c : candidates_) ++row_counts_[{c.row.shaderset, c.row.element}];
    // A shader reads its constants by offset and mixes for one kind of surface: only materials alike in both share shaders.
    std::map<std::pair<Surface, std::vector<std::tuple<u64, u32, u16>>>, std::vector<QuestMaterialCandidate*>> alike;
    for (QuestMaterialCandidate& c : candidates_) {
        std::vector<std::tuple<u64, u32, u16>> constants;
        for (const auto& [name, handle] : c.properties) constants.emplace_back(name, handle.offset, handle.size);
        alike[{surface_of(state_of(c)), std::move(constants)}].push_back(&c);
    }
    for (const auto& [_, materials] : alike) {
        std::set<std::pair<u64, u32>> rows;
        for (const QuestMaterialCandidate* c : materials)
            for (const ShadersetRowKey& r : c->rows) rows.emplace(r.shaderset, r.element);
        for (QuestMaterialCandidate* c : materials) {
            c->sibling_rows.clear();
            for (const auto& [shaderset, element] : rows)
                if (const ShadersetRowKey r{shaderset, element}; std::ranges::find(c->rows, r) == c->rows.end()) c->sibling_rows.push_back(r);
        }
    }
    fallback_.reset();
    for (std::size_t i = 0; i < candidates_.size(); ++i) {
        const QuestMaterialCandidate& c = candidates_[i];
        if (!plain(c)) continue;
        if (!fallback_) {
            fallback_ = i;
            continue;
        }
        const QuestMaterialCandidate& f = candidates_[*fallback_];
        const std::size_t rc = row_materials(c.row), rf = row_materials(f.row);
        if (rc > rf || (rc == rf && std::make_pair(c.row.shaderset, c.row.element) < std::make_pair(f.row.shaderset, f.row.element))) fallback_ = i;
    }
}

QuestMaterialCapability QuestMaterialCapability::without(u64 shaderset) const {
    QuestMaterialCapability out;
    out.shadersets_ = shadersets_;
    out.shadersets_.erase(shaderset);
    for (const QuestMaterialCandidate& c : candidates_)
        if (!std::ranges::binary_search(c.shadersets, shaderset)) out.candidates_.push_back(c);
    out.index();
    return out;
}

std::size_t QuestMaterialCapability::row_materials(const ShadersetRowKey& row) const noexcept {
    const auto it = row_counts_.find({row.shaderset, row.element});
    return it == row_counts_.end() ? 0 : it->second;
}

const QuestMaterialCandidate* QuestMaterialCapability::fallback() const noexcept { return fallback_ ? &candidates_[*fallback_] : nullptr; }

std::optional<QuestRowPick> quest_row_for(const DrawRow& pc, std::span<const DrawRow> quest, std::span<const u8> pc_bytes, const MaterialStepInputs& in) {
    PcRow pc_row = pc_row_of(in, pc.row, pc.site);
    pc_row.layouts = pc.draws;
    std::optional<QuestRowPick> own;
    for (const DrawRow& q : quest) {
        if (q.site != pc.site || !same_instancing(in, pc_row, q.row) || !vs_gate_passes(in, q.row, pc.draws)) continue;
        const bool same_light = reads_baked_light(in, q.row, platform::Platform::Android) == pc_row.lit;
        if (!own || same_light) own = QuestRowPick{q.row};
        if (same_light) break;
    }
    if (own) return own;

    const Result<codecs::MaterialResource> stock = decode_pc_material(pc.material, pc_bytes);
    if (!stock.ok()) return std::nullopt;
    const u16 stock_class = codecs::convert_class_bit(stock.value().material_type, stock.value().blend_mode);
    const auto same_class = [&](const QuestMaterialCandidate& c) { return c.convert_class == stock_class; };
    const auto same_constants = [&](const QuestMaterialCandidate& c) {
        const Result<codecs::MaterialResource> other = same_class(c) ? decode_pc_material(c.material, c.bytes) : Result<codecs::MaterialResource>(std::vector<Diagnostic>{});
        return other.ok() && std::ranges::equal(stock.value().prop_handles, other.value().prop_handles, [](const auto& x, const auto& y) {
            return x.first == y.first && x.second.offset == y.second.offset && x.second.size == y.second.size;
        });
    };
    const auto nearest = [&](bool gate, const std::function<bool(const QuestMaterialCandidate&)>& eligible) {
        return nearest_candidate(pc.material, stock.value(), stock.value().texture_bindings, std::span(&pc_row, 1), in, gate, eligible);
    };
    StandIn made = nearest(true, same_constants);
    if (made.candidate == nullptr) made = nearest(true, same_class);
    for (const bool gate : {true, false})
        if (made.candidate == nullptr) made = nearest(gate, plain);
    if (made.candidate == nullptr) return std::nullopt;
    return QuestRowPick{made.rows.front(), made.candidate->material};
}

namespace {

// How much a see-through stand-in covers where the PC material says it with a picture the stand-in has no slot for. PC
// glass adds its colour to what its transmittance picture lets through; Quest glass covers with its colour.
f32 lost_opacity(const codecs::MaterialResource& pc, std::span<const TextureBinding> textures, std::span<const TextureBinding> lost, const MaterialStepInputs& in) {
    static const u64 kTransmittance = static_cast<u64>(rad_hash("layer0_transmittance_map"));
    constexpr f32 kUnknown = .5f, kLeast = .15f, kMost = .85f;   // glass stays visible, and is never a solid plate
    const auto mean = [&](u64 texture) {
        const auto colour = in.mean_colour ? in.mean_colour(texture) : std::nullopt;
        return colour ? std::optional(std::ranges::max(*colour)) : std::nullopt;
    };
    if (blend_look(pc.blend_mode) == BlendLook::AddsAndFilters) {
        const auto through = std::ranges::find(textures, kTransmittance, &TextureBinding::first);
        const std::optional<f32> light = through != textures.end() ? mean(through->second) : std::nullopt;
        return light ? std::clamp(1.f - *light, kLeast, kMost) : kUnknown;
    }
    const auto opacity = std::ranges::find_if(lost, [](const TextureBinding& b) { return codecs::shader_input_role(b.first) == InputRole::Opacity; });
    if (opacity == lost.end() || blend_look(pc.blend_mode) != BlendLook::Covers) return 1.f;
    return std::clamp(pc_opacity(pc, textures, in), kLeast, 1.f);
}

Result<MaterialDecision> decide_for_all(u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs& in) {
    Result<codecs::MaterialResource> stock = decode_pc_material(material, pc_bytes);
    if (!stock.ok()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
    const std::span<const codecs::DrawVertexLayout> draws = in.draws_of ? in.draws_of(material) : std::span<const codecs::DrawVertexLayout>{};

    MaterialDecision d;
    d.material = material;
    const std::span<const codecs::DrawVertexLayout> level_draws = in.level_draws_of ? in.level_draws_of(material) : draws;
    if (!level_draws.empty()) d.original = level_draws.front().row;
    else if (!draws.empty()) d.original = draws.front().row;
    const auto on_quest = [&](const codecs::DrawVertexLayout& draw) { return in.capability->has_shaderset(draw.row.shaderset); };
    if (std::ranges::all_of(draws, on_quest) && std::ranges::all_of(level_draws, on_quest) && (!draws.empty() || transform_material(pc_bytes, *in.layouts).ok())) {
        d.target = d.original;
        return d;
    }

    const std::vector<PcRow> pc_rows = pc_rows_of(draws, in);
    std::vector<ShadersetRowKey> pc_keys;
    for (const PcRow& r : pc_rows) pc_keys.push_back(r.row);
    const std::vector<TextureBinding> textures = textures_drawn(stock.value(), pc_keys, in);
    const DrawState pc_state{stock.value().material_type, stock.value().blend_mode};
    StandIn made;
    const auto nearest = [&](bool gate, const std::function<bool(const QuestMaterialCandidate&)>& eligible) {
        if (made.candidate == nullptr && !pc_rows.empty()) made = nearest_candidate(material, stock.value(), textures, pc_rows, in, gate, eligible);
    };
    const auto of_surface = [](Surface wanted) { return [wanted](const QuestMaterialCandidate& c) { return surface_of(state_of(c)) == wanted; }; };
    nearest(true, of_surface(surface_of(pc_state)));
    // A decal keeps its outline cut out or blended, whichever Quest has a shader for.
    if (surface_of(pc_state) == Surface::SeeThrough && blend_look(pc_state.blend_mode) != BlendLook::Adds) nearest(true, of_surface(Surface::Cutout));
    if (surface_of(pc_state) == Surface::Cutout) nearest(true, [](const QuestMaterialCandidate& c) { return blend_look(c.blend_mode) == BlendLook::Covers; });
    d.outcome = made.candidate != nullptr ? MaterialOutcome::Nearest : MaterialOutcome::Fallback;
    nearest(true, plain);
    nearest(false, plain);
    if (made.candidate == nullptr) {
        made.candidate = in.capability->fallback();
        if (made.candidate != nullptr) {
            for (const PcRow& r : pc_rows) made.rows.push_back(fallback_row(in, r, *made.candidate));
            if (made.rows.empty()) made.rows.push_back(made.candidate->row);
        }
    }
    const QuestMaterialCandidate* pick = made.candidate;
    if (pick == nullptr)
        return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.MATERIAL.NO_FALLBACK",
                                        "no stock material drawn only with Quest shadersets is opaque with a base colour map and a tint", id_name(material, IdKind::Material),
                                        std::nullopt}};
    d.target = made.rows.front();
    for (std::size_t i = 0; i < pc_rows.size(); ++i) d.rows.emplace_back(pc_rows[i].row, made.rows[i]);
    for (const PcRow& own : pc_rows_of(level_draws, in)) {
        if (std::ranges::find(pc_rows, own.row, &PcRow::row) != pc_rows.end()) continue;
        const auto at_site = [&](const ShadersetRowKey& r) { return same_place(in, own, r); };
        const auto fits = [&](const ShadersetRowKey& r) { return at_site(r) && vs_gate_passes(in, r, own.layouts); };
        auto row = std::ranges::find_if(pick->rows, [&](const ShadersetRowKey& r) { return reads_baked_light(in, r, platform::Platform::Android) == own.lit && fits(r); });
        if (row == pick->rows.end()) row = std::ranges::find_if(pick->rows, fits);
        if (row == pick->rows.end()) row = std::ranges::find_if(pick->rows, at_site);
        d.rows.emplace_back(own.row, row == pick->rows.end() ? fallback_row(in, own, *pick) : *row);
    }
    d.template_material = pick->material;
    const Pictures pictures = place_pictures(pictures_shown(*pick, made.rows, in), textures, pc_keys, in);
    std::vector<TextureBinding> bumps, others;
    std::ranges::partition_copy(pictures.lost, std::back_inserter(bumps), std::back_inserter(others), [](const TextureBinding& b) {
        const InputRole role = codecs::shader_input_role(b.first);
        return role == InputRole::Normal || role == InputRole::Surface;
    });
    d.pictures = pictures.shown;
    d.lost_slots = slot_names(others);
    d.loses_bumps = !bumps.empty();
    std::vector<TextureBinding> plain_bindings;
    for (const ShownPicture& p : pictures.shown)
        if (p.pc_input == 0) plain_bindings.emplace_back(p.input, 0);
    d.plain_slots = slot_names(plain_bindings);

    const bool coloured = std::ranges::any_of(textures, [](const TextureBinding& b) { return codecs::shader_input_role(b.first) == InputRole::Albedo; });
    constexpr u16   kAddsByAlpha = 8;
    const bool      faint = faint_glow(stock.value(), textures, in);
    const DrawState state = stand_in_state(faint ? DrawState{pc_state.material_type, kAddsByAlpha} : pc_state, state_of(*pick), coloured);
    d.material_type = state.material_type;
    d.blend_mode = state.blend_mode;
    const Surface   surface = surface_of(state);
    const BlendLook mix = blend_look(state.blend_mode);
    if (mix == BlendLook::Adds && blend_look(pc_state.blend_mode) == BlendLook::Covers) d.glow_strength = pc_opacity(stock.value(), textures, in);
    if (mix == BlendLook::Covers) d.opacity = lost_opacity(stock.value(), textures, pictures.lost, in);
    if (surface == Surface::SeeThrough && surface_of(pc_state) == Surface::Solid) d.differences.push_back("does not bend the view behind it");
    else if (surface != surface_of(pc_state)) d.differences.push_back(surface == Surface::Solid ? "solid on Quest" : surface == Surface::Cutout ? "cut out instead of see-through" : "see-through instead of cut out");
    else if (mix != blend_look(pc_state.blend_mode))
        d.differences.push_back(mix == BlendLook::Adds ? "only brightens what is behind it" : mix == BlendLook::Covers ? "covers what is behind it without tinting it" : "brightens and tints what is behind it");
    const std::set<u64> scrolls = scrolls_of(stock.value(), textures, pc_keys);
    const bool pc_flows = std::ranges::any_of(textures, [](const TextureBinding& b) { return is_flow({b.first, b.second, b.first}); });
    if ((!scrolls.empty() || pc_flows) && std::ranges::none_of(scrolls, [&](u64 key) { return pick->properties.contains(key); }) && std::ranges::none_of(d.pictures, is_flow))
        d.differences.push_back("stands still on Quest");
    std::set<u64> models;
    for (const codecs::DrawVertexLayout& draw : draws) models.insert(draw.model);
    d.models.assign(models.begin(), models.end());
    return d;
}

// The decision for the draws of mesh lists alone, or for all the others.
Result<MaterialDecision> decide_for(bool mesh_lists, u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs& in) {
    const auto only = [&](const auto& draws_of) {
        std::vector<codecs::DrawVertexLayout> draws;
        for (const codecs::DrawVertexLayout& d : draws_of(material))
            if (drawn_by_mesh_list(in, d.row) == mesh_lists) draws.push_back(d);
        return draws;
    };
    const std::vector<codecs::DrawVertexLayout> all = only(in.draws_of), level = in.level_draws_of ? only(in.level_draws_of) : all;
    MaterialStepInputs part = in;
    part.draws_of = [&](u64) { return std::span(all); };
    part.level_draws_of = [&](u64) { return std::span(level); };
    return decide_for_all(material, pc_bytes, part);
}

bool drawn_in_both(u64 material, const MaterialStepInputs& in) {
    if (!in.draws_of || !in.site_of) return false;
    const auto draws = in.draws_of(material);
    const auto by_list = [&](const codecs::DrawVertexLayout& d) { return drawn_by_mesh_list(in, d.row); };
    return std::ranges::any_of(draws, by_list) && !std::ranges::all_of(draws, by_list);
}

}  // namespace

bool drawn_by_mesh_list(const MaterialStepInputs& in, const ShadersetRowKey& pc_row) {
    const std::optional<DrawSite> site = site_of(in, pc_row);
    return site == DrawSite::Scene || (site == DrawSite::Level && reads_instances(in, pc_row, platform::Platform::Win10) == false);
}

Result<MaterialDecision> decide_material(u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs& in) {
    Result<MaterialDecision> shared = decide_for_all(material, pc_bytes, in);
    if (!shared.ok() || shared.value().outcome == MaterialOutcome::Same || !drawn_in_both(material, in)) return shared;
    Result<MaterialDecision> walls = decide_for(false, material, pc_bytes, in);
    if (!walls.ok() || walls.value().outcome != MaterialOutcome::Nearest || walls.value().template_material == shared.value().template_material) return shared;
    const Result<MaterialDecision> scene = decide_scene_copy(material, pc_bytes, in);
    if (!scene.ok() || scene.value().outcome == MaterialOutcome::Same) return shared;
    walls.value().scene_copy = scene.value().material;
    return walls;
}

Result<MaterialDecision> decide_scene_copy(u64 material, std::span<const u8> pc_bytes, const MaterialStepInputs& in) {
    static const u64 kSceneCopy = static_cast<u64>(rad_hash("quest_scene_copy"));
    Result<MaterialDecision> d = decide_for(true, material, pc_bytes, in);
    if (d.ok()) d.value().material = material ^ kSceneCopy;   // the same name in every level of a map
    return d;
}

Result<MaterialDecision> decide_place_copy(u64 material, std::span<const u8> pc_bytes, std::span<const codecs::DrawVertexLayout> draws, const MaterialStepInputs& in) {
    MaterialStepInputs part = in;
    part.draws_of = [draws](u64) { return draws; };
    part.level_draws_of = nullptr;
    return decide_for_all(material, pc_bytes, part);
}

std::string pictures_text(const MaterialDecision& d) {
    std::string text = d.lost_slots.empty() ? "every texture map carried" : "lost: " + listed(d.lost_slots);
    if (!d.differences.empty()) text += "; " + listed(d.differences);
    if (d.loses_bumps) text += "; no bumps on Quest";   // the report page reads these words
    if (!d.plain_slots.empty()) text += "; left plain, as the PC material has no picture for it: " + listed(d.plain_slots);
    return text;
}

Result<std::vector<u8>> quest_material_bytes(std::span<const u8> pc_bytes, const MaterialDecision& d, const MaterialStepInputs& in) {
    if (d.outcome == MaterialOutcome::Same) {
        Result<QuestMaterial> quest = transform_material(pc_bytes, *in.layouts);
        if (!quest.ok()) return fail_with(quest.diagnostics());
        return std::move(quest.value().bytes);
    }
    const auto pick = std::ranges::find(in.capability->candidates(), d.template_material, &QuestMaterialCandidate::material);
    if (pick == in.capability->candidates().end())
        return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.MATERIAL.NO_TEMPLATE", "the chosen Quest material is not in the capability",
                                        id_name(d.material, IdKind::Material), std::nullopt, d.material, IdKind::Material}};
    Result<codecs::MaterialResource> stock = decode_pc_material(d.material, pc_bytes);
    Result<codecs::MaterialResource> made = decode_pc_material(pick->material, pick->bytes);
    if (!stock.ok()) return fail_with(stock.diagnostics());
    if (!made.ok()) return fail_with(made.diagnostics());
    bind_pictures(made.value(), d.pictures);
    set_constants(made.value(), stock.value(), d);
    // The game reads these three from the material, not from its shader.
    made.value().material_type = d.material_type;
    made.value().blend_mode = d.blend_mode;
    made.value().flags = (made.value().flags & ~kTwoSided) | (stock.value().flags & kTwoSided);
    Result<QuestMaterial> quest = transform_material(codecs::encode_material_resource(made.value()), *in.layouts);
    if (!quest.ok()) return fail_with(quest.diagnostics());
    Result<codecs::MaterialResource> placed = decode_pc_material(d.material, quest.value().bytes);
    if (!placed.ok()) return fail_with(placed.diagnostics());
    add_missing_properties(placed.value(), stock.value());   // only now: the choice of the layout must not depend on them
    return codecs::encode_material_resource(placed.value());
}

std::unique_ptr<StepRule> make_material_rule(MaterialStepInputs inputs, std::string subject) {
    return std::make_unique<MaterialRule>(std::move(inputs), std::move(subject));
}

Status run_material_steps(EmitGroup& group, const EmitContext& ctx, ConversionReport& report, const MaterialStepInputs& inputs,
                          std::string_view subject) {
    const MaterialRule rule(inputs, std::string(subject));
    return run_steps(rule, group, ctx, report);
}

}  // namespace echo::quest
