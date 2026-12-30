#include <echo/codecs/material_convert.hpp>

#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/material_params.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string>

namespace echo::codecs {
namespace {

u64 key(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::string hex(u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(v));
    return text;
}

const char* usage_name(MeshUsage u) {
    switch (u) {
    case MeshUsage::Position: return "POSITION";
    case MeshUsage::Color: return "COLOR";
    case MeshUsage::Normal: return "NORMAL";
    case MeshUsage::Tangent: return "TANGENT";
    case MeshUsage::TexCoord: return "TEXCOORD";
    case MeshUsage::PrevPosition: return "PREVPOSITION";
    }
    return "?";
}

// UNORM, SNORM and FLOAT vertex data all reach the shader as float; CGVertexFormat type 0 is the one integer type.
std::optional<InputFormatClass> format_class(u8 type) {
    switch (static_cast<MeshCompType>(type)) {
    case MeshCompType::Unorm8:
    case MeshCompType::Unorm16:
    case MeshCompType::Snorm16:
    case MeshCompType::Float32: return InputFormatClass::Float;
    }
    if (type == 0) return InputFormatClass::Uint;
    return std::nullopt;
}

Result<ConvertPlan> refuse(std::string_view code, std::string message, u64 stock_key) {
    return Result<ConvertPlan>(std::vector<Diagnostic>{{Severity::Blocking, std::string(code), std::move(message), hex(stock_key), {}}});
}

// What a family row offers once a material is converted onto it: route 1 for Colour, and for glow route 1 on
// both glow controls with the emissive law on (kLawHasEmissive).
struct RowControls {
    bool colour{};
    bool glow{};
    u64  glow_strength{};
    u8   glow_strength_count{};
    std::vector<std::pair<u64, InputRole>> inputs;   // the inputs the row binds or requires, with their roles
};

std::vector<u64> family_inputs(const MaterialFamily& family) {
    std::vector<u64> inputs;
    for (const auto& [input, texture] : family.bindings) inputs.push_back(input);
    for (const u64 input : family.required_inputs) {
        if (std::find(inputs.begin(), inputs.end(), input) == inputs.end()) inputs.push_back(input);
    }
    return inputs;
}

RowControls row_controls(const MaterialFamily& family) {
    model::MaterialBody stock_look;
    stock_look.look = model::BodyLook::StockLook;
    const MaterialResource res = material_resource_from_body(stock_look, {}, &family);
    const MaterialRoutes routes = material_routes(res, &family, {}, ColourUse::None);
    RowControls out;
    out.colour = routes.colour.route == Route::Handle;
    out.glow = routes.glow_colour.route == Route::Handle && routes.glow_strength.route == Route::Handle &&
               (material_law_params(res).flags & kLawHasEmissive) != 0u;
    if (routes.glow_strength.route == Route::Handle) {
        out.glow_strength = static_cast<u64>(routes.glow_strength.handle_or_input);
        if (const MatPropHandle* h = res.find_property(out.glow_strength)) out.glow_strength_count = static_cast<u8>(h->size / 4);
    }
    for (const u64 input : family_inputs(family)) out.inputs.emplace_back(input, shader_input_role(input));
    return out;
}

// Building a row's blob is the cost of a plan, so the stock rows' controls are computed once. A family from
// anywhere else is computed per call.
const RowControls& controls_of(const MaterialFamily& family, RowControls& scratch) {
    static const std::vector<RowControls> stock = [] {
        std::vector<RowControls> out;
        for (const MaterialFamily& f : material_families()) out.push_back(row_controls(f));
        return out;
    }();
    const std::span<const MaterialFamily> all = material_families();
    if (!all.empty() && &family >= all.data() && &family < all.data() + all.size()) return stock[static_cast<std::size_t>(&family - all.data())];
    scratch = row_controls(family);
    return scratch;
}

std::optional<u64> input_of_role(std::span<const std::pair<u64, InputRole>> inputs, InputRole role) {
    for (const auto& [input, input_role] : inputs) {
        if (input_role == role) return input;
    }
    return std::nullopt;
}

struct StockBinding {
    u64       input{};
    u64       texture{};
    InputRole role{};
};

// The engine reads the map only with bit 9 set, so a material without it carries nothing.
std::vector<StockBinding> stock_bindings(const MaterialResource& stock) {
    std::vector<StockBinding> out;
    if (!stock.overrides_textures()) return out;
    for (const auto& [input, texture] : stock.texture_bindings) out.push_back({input, texture, shader_input_role(input)});
    return out;
}

struct Carried {
    std::vector<std::pair<u64, u64>> bindings;
    std::vector<std::pair<u64, u64>> dropped;
    int                              roles{};
};

// Emissive maps are not carried: the glow rule below binds the emissive input itself.
bool carryable_role(InputRole role) { return role != InputRole::Unknown && role != InputRole::Emissive; }

// The stock map carried by role onto the row's inputs; where nothing is carried the row's defaults show. A glow conversion binds the emissive
// input to the stock white (uniform glow) or to the albedo map when the glow follows the texture; any other
// conversion binds it white too, so the row's default emissive art never shows.
Carried carry_bindings(const ConvertRequest& req, const MaterialFamily& family, const RowControls& row, std::span<const StockBinding> stock) {
    const std::span<const std::pair<u64, InputRole>> inputs = row.inputs;
    Carried out;
    std::optional<u64> albedo_texture;
    for (const StockBinding& b : stock) {
        if (!carryable_role(b.role) || b.texture == 0) continue;
        const std::optional<u64> target = input_of_role(inputs, b.role);
        const bool taken = target && std::any_of(out.bindings.begin(), out.bindings.end(), [&](const auto& bound) { return bound.first == *target; });
        if (!target || taken) {
            out.dropped.emplace_back(b.input, b.texture);
            continue;
        }
        out.bindings.emplace_back(*target, b.texture);
        ++out.roles;
        if (b.role == InputRole::Albedo) albedo_texture = b.texture;
    }
    if (const std::optional<u64> emissive = input_of_role(inputs, InputRole::Emissive)) {
        u64 texture = key("common_white");
        if (req.need_glow && req.glow_follows_texture) {
            if (!albedo_texture) {
                if (const std::optional<u64> albedo = input_of_role(inputs, InputRole::Albedo)) {
                    const auto bound = std::find_if(family.bindings.begin(), family.bindings.end(), [&](const auto& b) { return b.first == *albedo; });
                    if (bound != family.bindings.end()) albedo_texture = bound->second;
                }
            }
            if (albedo_texture) texture = *albedo_texture;
        }
        out.bindings.emplace_back(*emissive, texture);
    }
    std::sort(out.bindings.begin(), out.bindings.end(), [](const auto& a, const auto& b) { return static_cast<std::int64_t>(a.first) < static_cast<std::int64_t>(b.first); });
    return out;
}

struct MissingInput {
    u64                model{};
    u32                draw{};
    VertexInputElement input;
};

}  // namespace

u16 convert_class_bit(u16 material_type, u16 blend_mode) noexcept {
    const int pass = material_type_is_transparent(material_type) ? 2 : material_type_is_main_pass(material_type) ? 1 : 0;
    const EngineBlendState state = engine_blend_state(blend_mode).value_or(EngineBlendState{});
    const int blend = state.enable ? 2 : state.alpha_to_coverage ? 1 : 0;
    return static_cast<u16>(1u << (pass * 3 + blend));
}

u16 row_convert_classes(u64 shaderset, u32 element) noexcept {
    const std::span<const ConvertRowClasses> rows = convert_row_classes();
    const auto at = std::lower_bound(rows.begin(), rows.end(), std::pair{shaderset, element}, [](const ConvertRowClasses& r, const std::pair<u64, u32>& k) {
        return std::pair{r.shaderset, r.element} < k;
    });
    return at != rows.end() && at->shaderset == shaderset && at->element == element ? at->classes : 0;
}

u8 row_gi_slices(u64 shaderset, u32 element) noexcept {
    struct Row { u64 shaderset; u32 element; u8 slices; };
    static constexpr Row kRows[] = {
#include "gi_encoding_table.inc"
    };
    const auto it = std::lower_bound(std::begin(kRows), std::end(kRows), std::make_pair(shaderset, element),
                                     [](const Row& r, const std::pair<u64, u32>& k) { return std::make_pair(r.shaderset, r.element) < k; });
    return it != std::end(kRows) && it->shaderset == shaderset && it->element == element ? it->slices : 0;
}

std::optional<VertexInputElement> first_missing_input(std::span<const VertexInputElement> reads,
                                                      std::span<const MeshVertexElement> provided) {
    for (const VertexInputElement& read : reads) {
        const bool supplied = std::any_of(provided.begin(), provided.end(), [&](const MeshVertexElement& p) {
            return p.usage == static_cast<u8>(read.usage) && p.usage_index == read.usage_index && p.components >= read.components &&
                   format_class(p.type) == read.format;
        });
        if (!supplied) return read;
    }
    return std::nullopt;
}

Result<ConvertPlan> plan_conversion(const ConvertRequest& req, std::span<const MaterialFamily> families, const VsInputsOf& vs_inputs) {
    if (req.stock == nullptr || req.draws.empty()) return refuse(kConvertNoDraws, std::string(kConvertNoDrawsSentence), static_cast<u64>(req.stock_key));
    const u16 stock_class = convert_class_bit(req.stock->material_type, req.stock->blend_mode);
    const std::vector<StockBinding> stock = stock_bindings(*req.stock);
    const u8 gi_slices = row_gi_slices(req.draws.front().row.shaderset, req.draws.front().row.element);
    for (const DrawVertexLayout& draw : req.draws) {
        if (draw.row.shaderset == 0 || row_gi_slices(draw.row.shaderset, draw.row.element) != gi_slices) {
            return refuse(kConvertGiEncoding,
                          "The models that use this material read its baked lighting in different ways, so no one colourable shader can "
                          "replace it and still bake. It was not converted.",
                          static_cast<u64>(req.stock_key));
        }
    }

    const MaterialFamily* best = nullptr;
    Carried best_carried;
    std::optional<MissingInput> first_gate_refusal;
    std::size_t capable = 0, gi_matched = 0;
    bool only_drawn_rows = true;
    for (const MaterialFamily& family : families) {
        // A row a draw uses now fits the material's pass and blend: the game draws it there already (a movable's own row).
        const bool drawn_on = std::ranges::any_of(req.draws, [&](const DrawVertexLayout& d) { return d.row == ShadersetRowKey{family.shaderset, family.element}; });
        only_drawn_rows = only_drawn_rows && drawn_on;
        if ((row_convert_classes(family.shaderset, family.element) & stock_class) == 0 && !drawn_on) continue;
        RowControls scratch;
        const RowControls& controls = controls_of(family, scratch);
        if (!controls.colour || (req.need_glow && !controls.glow)) continue;
        ++capable;
        if (row_gi_slices(family.shaderset, family.element) != gi_slices) continue;
        ++gi_matched;
        const Result<std::vector<VertexInputElement>> reads = vs_inputs({family.shaderset, family.element});
        if (!reads.ok()) continue;
        std::optional<MissingInput> missing;
        for (const DrawVertexLayout& draw : req.draws) {
            if (const std::optional<VertexInputElement> lacks = first_missing_input(reads.value(), draw.elements)) {
                missing = MissingInput{draw.model, draw.draw, *lacks};
                break;
            }
        }
        if (missing) {
            if (!first_gate_refusal) first_gate_refusal = missing;
            continue;
        }
        Carried carried = carry_bindings(req, family, controls, stock);
        const bool better = best == nullptr || carried.roles > best_carried.roles ||
                            (carried.roles == best_carried.roles && family.stock_materials > best->stock_materials);
        if (better) {
            best = &family;
            best_carried = std::move(carried);
        }
    }

    if (best == nullptr && capable > 0 && gi_matched == 0) {
        return refuse(kConvertGiEncoding,
                      std::string("No colourable shader") + (req.need_glow ? " with a glow" : "") +
                          " reads this material's baked lighting the way its own shader does, so converting it would stop the level "
                          "from baking. It was not converted.",
                      static_cast<u64>(req.stock_key));
    }
    if (best == nullptr) {
        std::string why;
        if (first_gate_refusal) {
            const VertexInputElement& in = first_gate_refusal->input;
            why = " Every row with the controls fails on a draw: the first one's vertex shader reads " + std::string(usage_name(in.usage)) + std::to_string(in.usage_index) +
                  " (" + std::to_string(in.components) + " components), which model " + hex(first_gate_refusal->model) + " draw " +
                  std::to_string(first_gate_refusal->draw) + " does not provide.";
        } else if (capable == 0 && only_drawn_rows) {
            // The caller offered only the rows the draws already use (a movable keeps its own model's row, FWR-185).
            why = std::string(" The props that draw it keep the shader they draw it with, and that shader lacks a Colour") +
                  (req.need_glow ? " or Glow" : "") + " control.";
        } else if (capable == 0) {
            why = std::string(" No stock row with a Colour") + (req.need_glow ? " and a Glow" : "") + " control draws this material's pass and blend.";
        } else {
            why = " No capable row's vertex shader could be read.";
        }
        return refuse(kConvertNoCompatibleRow, std::string(kConvertNoCompatibleRowSentence) + why, static_cast<u64>(req.stock_key));
    }

    ConvertPlan plan;
    plan.target = {best->shaderset, best->element};
    plan.converted_from = req.stock_key;
    plan.converted_from_sha = req.stock_sha;
    plan.bindings = std::move(best_carried.bindings);
    plan.dropped = std::move(best_carried.dropped);
    plan.gi_slices = gi_slices;
    const std::optional<std::array<f32, 4>> tint = read_param(*req.stock, Symbol64{key("layer0.basecolor.tint")});
    plan.bakecolor = tint ? Vec4{(*tint)[0], (*tint)[1], (*tint)[2], 1.f} : Vec4{1.f, 1.f, 1.f, 1.f};
    std::set<u64> models;
    for (const DrawVertexLayout& draw : req.draws) models.insert(draw.model);
    plan.models_changed.assign(models.begin(), models.end());
    const bool keeps_shader = std::ranges::all_of(req.draws, [&](const DrawVertexLayout& draw) { return draw.row == plan.target; });
    const std::size_t count = plan.models_changed.size();
    plan.sentence = std::string(keeps_shader ? "This keeps the material's shader and makes its colour editable" : "This changes the material's shader type to one with an editable colour") +
                    ", on the " + (count == 1 ? "model that uses it." : std::to_string(count) + " models that use it.");
    return plan;
}

model::MaterialBody convert_material(const MaterialResource& stock, const ConvertPlan& plan) {
    model::MaterialBody body;
    body.look = model::BodyLook::StockLook;
    body.blendmode = stock.blend_mode;
    body.mattype = stock.material_type;
    body.flags = stock.flags;
    body.bakecolor = plan.bakecolor;
    body.converted_from = plan.converted_from;
    body.converted_from_sha = plan.converted_from_sha;
    for (const auto& [input, texture] : plan.bindings) body.stock_textures.emplace_back(Symbol64{input}, Symbol64{texture});
    // A stock material that does not glow converts dark: the row's own glow strength starts at 0.
    if ((material_law_params(stock).flags & kLawHasEmissive) == 0u) {
        if (const MaterialFamily* family = material_family(plan.target.shaderset, plan.target.element)) {
            const RowControls controls = row_controls(*family);
            if (controls.glow_strength != 0 && controls.glow_strength_count >= 1 && controls.glow_strength_count <= 4) {
                body.params.push_back({Symbol64{controls.glow_strength}, controls.glow_strength_count, {0.f, 0.f, 0.f, 0.f}});
            }
        }
    }
    return body;
}

bool row_glows(u64 shaderset, u32 element) {
    const MaterialFamily* family = material_family(shaderset, element);
    if (family == nullptr) return false;
    RowControls scratch;
    return controls_of(*family, scratch).glow;
}

}  // namespace echo::codecs
