#include <echo/codecs/material_conform.hpp>

#include <echo/codecs/material_author.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/static_instance_resource.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::codecs {
namespace {

u64 key(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

bool signed_less(u64 a, u64 b) { return static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b); }

bool is_basecolor_tint(u64 name) { return name == key("basecolor.tint") || name == key("layer0.basecolor.tint"); }

// The handle's words in the own blob; nullopt when the handle points outside it.
std::optional<std::span<const u32>> own_words(const MaterialResource& own, const MatPropHandle& h) {
    if (!h.valid() || h.offset % 4 != 0 || h.size % 4 != 0) return std::nullopt;
    const std::size_t first = h.offset / 4, count = h.size / 4;
    if (first + count > own.properties.size()) return std::nullopt;
    return std::span<const u32>(own.properties).subspan(first, count);
}

Vec4 own_bakecolor(const MaterialResource& own) {
    const auto finite = [](std::span<const f32> v) { return std::all_of(v.begin(), v.end(), [](f32 x) { return std::isfinite(x); }); };
    f32 colour[4];
    std::memcpy(colour, own.color_bits, sizeof colour);
    for (const char* name : {"basecolor.tint", "layer0.basecolor.tint"}) {
        const MatPropHandle* h = own.find_property(key(name));
        if (h == nullptr) continue;
        const std::optional<std::span<const u32>> words = own_words(own, *h);
        if (!words || words->size() < 3) continue;
        f32 tint[4] = {0.f, 0.f, 0.f, colour[3]};
        for (std::size_t i = 0; i < std::min<std::size_t>(words->size(), 4); ++i) tint[i] = std::bit_cast<f32>((*words)[i]);
        if (finite(tint)) return {tint[0], tint[1], tint[2], tint[3]};
    }
    if (finite(colour)) return {colour[0], colour[1], colour[2], colour[3]};
    return {1.f, 1.f, 1.f, 1.f};
}

// The layer a role input names: "layerN_<token>" is N; the bare and "shading_" spellings read as layer 0. An input
// spelled some other way sorts after every layer, so it is picked last.
int input_layer(u64 input) {
    static constexpr std::string_view kTokens[] = {"normal_map",   "normalmap_map",      "composite_normals", "normalmap",
                                                   "specular_map", "composite_specular", "specmap",           "composite_components"};
    for (std::string_view token : kTokens) {
        const std::string t(token);
        if (input == key(t) || input == key("shading_" + t)) return 0;
        for (int layer = 0; layer < 4; ++layer) {
            if (input == key("layer" + std::to_string(layer) + "_" + t)) return layer;
        }
    }
    return 4;
}

enum class Role { None, Normal, Data };
Role input_role(u64 input) {
    if (is_normal_map_input(input)) return Role::Normal;
    if (is_data_map_input(input)) return Role::Data;
    return Role::None;
}

struct ResolvedBindings {
    std::vector<std::pair<u64, u64>> bindings;   // (row input, project texture), own order
    std::vector<u64>                 lost;
    std::vector<std::pair<u64, u64>> moved;
};

ResolvedBindings resolve_bindings(const MaterialResource& own, const MaterialFamily& family) {
    std::vector<u64> row_inputs;
    for (const auto& [input, texture] : family.bindings) row_inputs.push_back(input);
    row_inputs.insert(row_inputs.end(), family.required_inputs.begin(), family.required_inputs.end());
    std::sort(row_inputs.begin(), row_inputs.end());
    row_inputs.erase(std::unique(row_inputs.begin(), row_inputs.end()), row_inputs.end());
    const auto on_row = [&](u64 input) { return std::binary_search(row_inputs.begin(), row_inputs.end(), input); };

    std::vector<std::pair<u64, u64>> own_bindings;
    std::unordered_set<u64>          seen;
    for (const auto& b : own.texture_bindings) {
        if (seen.insert(b.first).second) own_bindings.push_back(b);
    }
    // Same-name bindings claim their row inputs first, so a role move never takes an input the project fills itself.
    std::unordered_set<u64> filled;
    for (const auto& [input, texture] : own_bindings) {
        if (on_row(input)) filled.insert(input);
    }

    ResolvedBindings out;
    for (const auto& [input, texture] : own_bindings) {
        if (on_row(input)) {
            out.bindings.emplace_back(input, texture);
            continue;
        }
        if (g_mutant_conform_no_role_map) continue;
        const Role role = input_role(input);
        std::optional<u64> target;
        if (role != Role::None) {
            for (u64 candidate : row_inputs) {
                if (filled.contains(candidate) || input_role(candidate) != role) continue;
                if (!target || std::make_tuple(input_layer(candidate), candidate) < std::make_tuple(input_layer(*target), *target)) {
                    target = candidate;
                }
            }
        }
        if (target) {
            filled.insert(*target);
            out.bindings.emplace_back(*target, texture);
            out.moved.emplace_back(input, *target);
        } else {
            out.lost.push_back(input);
        }
    }
    std::sort(out.lost.begin(), out.lost.end());
    return out;
}

void count_refusal(ConformLoss& loss, std::string_view code) {
    if (code == "MAT.PARAM.UNKNOWN") ++loss.refused_unknown;
    else if (code == "MAT.PARAM.READ_ONLY") ++loss.refused_toggle;
    else if (code == "MAT.PARAM.RANGE") ++loss.refused_range;
    else ++loss.refused_size;
}

std::string_view first_blocking_code(const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) return d.code;
    }
    return {};
}

}  // namespace

Result<MaterialConform> conform_material_to_family(const MaterialResource& own, const MaterialFamily& family) {
    MaterialConform out;
    ConformLoss&    loss = out.loss;

    model::MaterialBody body;
    body.look = model::BodyLook::OwnLook;
    body.blendmode = own.blend_mode;
    body.mattype = own.material_type;
    body.flags = own.flags;
    body.bakecolor = own_bakecolor(own);

    ResolvedBindings resolved = resolve_bindings(own, family);
    loss.lost_inputs = std::move(resolved.lost);
    loss.moved_inputs = std::move(resolved.moved);

    // One probe per param: a set applies all or nothing, so each is admitted on its own.
    std::vector<model::MaterialParam> admitted;
    std::unordered_set<u64>           probed;
    for (const auto& [name, handle] : own.prop_handles) {
        if (!handle.valid() || is_basecolor_tint(name) || !probed.insert(name).second) continue;
        model::MaterialParam p;
        p.name = Symbol64{name};
        const std::optional<std::span<const u32>> words = own_words(own, handle);
        if (!words || words->empty() || words->size() > 4) {
            ++loss.refused_size;
            continue;
        }
        p.count = static_cast<u8>(words->size());
        for (std::size_t i = 0; i < words->size(); ++i) p.value[i] = std::bit_cast<f32>((*words)[i]);
        body.params = {p};
        const Status probe = authored_params_status(body, resolved.bindings, &family);
        if (probe.ok()) admitted.push_back(p);
        else count_refusal(loss, first_blocking_code(probe));
    }
    std::sort(admitted.begin(), admitted.end(),
              [](const model::MaterialParam& a, const model::MaterialParam& b) { return signed_less(static_cast<u64>(a.name), static_cast<u64>(b.name)); });
    body.params = std::move(admitted);
    for (Status all = authored_params_status(body, resolved.bindings, &family); !all.ok() && !body.params.empty();
         all = authored_params_status(body, resolved.bindings, &family)) {
        count_refusal(loss, first_blocking_code(all));
        body.params.pop_back();
    }
    loss.carried = static_cast<u32>(body.params.size());

    if (g_mutant_conform_raw_defaults) {
        // Rev 1: the row's stock blob as it stands, without the authoring path's corrections or the own constants.
        model::MaterialBody raw = body;
        raw.look = model::BodyLook::StockLook;
        raw.converted_from = Symbol64{0};
        raw.params.clear();
        out.resource = material_resource_from_body(raw, resolved.bindings, &family);
        out.resource.properties.assign(family.properties.begin(), family.properties.end());
        loss.carried = 0;
    } else {
        out.resource = material_resource_from_body(body, resolved.bindings, &family);
    }

    const u32 coupled_mask = ~(kRowFreeFlagBits | kMaterialOverridesTextures);
    loss.flags_from_row = (own.flags & coupled_mask) != (out.resource.flags & coupled_mask);
    if (!g_mutant_conform_drop_free_bits) {
        out.resource.flags = (out.resource.flags & ~kRowFreeFlagBits) | (own.flags & kRowFreeFlagBits);
        loss.row_free_bits = own.flags & kRowFreeFlagBits;
    }

    std::unordered_set<u64> project_inputs;
    for (const auto& [input, texture] : resolved.bindings) project_inputs.insert(input);
    for (const auto& [input, texture] : out.resource.texture_bindings) {
        if (!project_inputs.contains(input)) ++loss.stand_in_inputs;
    }

    if (std::optional<MaterialRefusal> why = material_constants_refusal(out.resource, family)) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = "MAT.CONFORM.POSTCONDITION";
        d.message = "the material re-authored for this PC row still fails the export's check (" + why->code + ": " + why->message + ")";
        d.subject = "CMaterialResource";
        return Result<MaterialConform>(std::vector<Diagnostic>{std::move(d)});
    }
    return Result<MaterialConform>(std::move(out));
}

std::vector<DrawnMaterialRow> drawn_material_rows(std::span<const std::span<const std::uint8_t>> static_instance_tables,
                                                  const HeaderLookup& header) {
    std::vector<DrawnMaterialRow>                                     pairs;
    std::unordered_map<std::uint64_t, std::optional<ModelLoadFacts>> facts_of;   // one lookup and one walk per model
    std::unordered_map<std::uint64_t, std::uint32_t>                  placings;
    for (std::span<const std::uint8_t> table : static_instance_tables) {
        const Result<StaticInstanceResource> si = decode_static_instance_resource(table);
        if (!si.has_value()) continue;
        const std::vector<KeyValue64>& rows = si.value().shadersets;
        for (const StaticInstanceAsset& asset : si.value().assets) {
            const std::uint32_t placing = placings[asset.model]++;
            auto [facts, fresh] = facts_of.try_emplace(asset.model);
            if (fresh && header) {
                if (const std::optional<std::span<const std::uint8_t>> bytes = header(asset.model)) {
                    Result<ModelLoadFacts> read = model_load_facts(*bytes);
                    if (read.has_value()) facts->second = std::move(read.value());
                }
            }
            if (!facts->second) continue;
            const ModelLoadFacts& f = *facts->second;
            for (std::uint32_t r = 0; r < asset.shaderset_row_count && std::size_t{asset.first_shaderset} + r < rows.size() &&
                                      r < f.shaderset_materials.size();
                 ++r) {
                if (f.shaderset_materials[r] >= f.materials.size()) continue;
                const KeyValue64& row = rows[std::size_t{asset.first_shaderset} + r];
                pairs.push_back({asset.model, placing, r, f.materials[f.shaderset_materials[r]], row.key,
                                 static_cast<std::uint32_t>(row.value & 0xFFFFFFFFu)});
            }
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const DrawnMaterialRow& a, const DrawnMaterialRow& b) {
        return std::tie(a.model, a.placing, a.row) < std::tie(b.model, b.placing, b.row);
    });
    return pairs;
}

}  // namespace echo::codecs
