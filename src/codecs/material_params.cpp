#include <echo/codecs/material_params.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>

namespace echo::codecs {
namespace {

u64 key(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

// Bit 13 only makes the draw's props buffer CPU-written: the engine keeps the material's property block
// (+840, size +848) and copies it into the buffer on every draw, so blob edits show.
constexpr u32 kDynamicFlag = 1u << 13;

// The §6.1 Controls table, in panel order. Where several handles serve one control (Glow colour,
// Glow strength) they are listed in the audit's selection order and the first one present is shown.
struct Curated {
    std::string_view name;
    std::string_view label;
    PropertyControl  control;
    f32              min, max;
    bool             log_scale;
    bool             max_is_soft;   // above max is allowed: stock exceeds it (24 roughness, 1 opacity) or the engine does (F18)
};
constexpr Curated kCurated[] = {
    {"layer0.basecolor.tint", "Colour", PropertyControl::Colour, 0.f, 1.f, false, false},
    {"layer0.basecolor.intensity", "Colour strength", PropertyControl::Strength, 0.f, 4.f, false, false},
    {"layer0.emissive.tint", "Glow colour", PropertyControl::Colour, 0.f, 1.f, false, false},
    {"layer0_emissive_tint_color", "Glow colour", PropertyControl::Colour, 0.f, 1.f, false, false},
    {"layer0.emissive.intensity", "Glow strength", PropertyControl::Strength, 0.f, 100.f, true, true},
    {"layer0_emissive_intensity", "Glow strength", PropertyControl::Strength, 0.f, 100.f, true, true},
    {"emissivescale", "Glow strength", PropertyControl::Strength, 0.f, 100.f, true, true},
    {"layer0.specular.sqrtroughness", "Roughness", PropertyControl::Slider, 0.f, 1.f, false, true},
    {"layer0.specular.metallicoffset", "Metal", PropertyControl::Slider, 0.f, 1.f, false, false},
    {"layer0.normalmap.intensity", "Bumpiness", PropertyControl::Slider, 0.f, 2.f, false, false},
    {"opacityscale", "Opacity", PropertyControl::Slider, 0.f, 1.f, false, true},
};

// Names the Advanced list can spell: the curated ones plus every field material_law reads.
constexpr std::string_view kKnownNames[] = {
    "layer0.emissive.enabled",          "layer0.emissive.applyvtxcolor",     "layer0.emissive.fade.enablenear",
    "layer0.emissive.fade.enablefar",   "layer0.emissive.fade.nearstart",    "layer0.emissive.fade.nearend",
    "layer0.emissive.fade.farstart",    "layer0.emissive.fade.farend",       "opacitythreshold",
    "layer0.transmittance.scale",       "layer0.transmittance.tint",         "layer0.transmittance.enablefresnel",
    "layer0.transmittance.fresnelfactor", "layer0.specular.basecolortintoffset", "layer0.specular.diffuseintensity",
    "layer0.normalmap.enabled",
};

// Colour handles the shaders read (material_law, material_author's rim and layer rules) that no curated row names.
constexpr std::string_view kColourNames[] = {
    "layer1.emissive.tint",    "layer2.emissive.tint",    "layer1.basecolor.tint",   "layer2.basecolor.tint",
    "layer0.rimlighting.tint", "layer1.rimlighting.tint", "layer2.rimlighting.tint",
};

struct KnownName {
    std::string_view name;
    const Curated*   curated{};
};

// Every spelling above, hashed once: hashing the tables per handle per lookup was most of a cold glow index.
// Curated rows go in first and the first spelling of a hash is kept, as the in-order scans answered.
const std::unordered_map<u64, KnownName>& known_names() {
    static const std::unordered_map<u64, KnownName> table = [] {
        std::unordered_map<u64, KnownName> names;
        for (const Curated& c : kCurated) names.try_emplace(key(c.name), KnownName{c.name, &c});
        for (std::string_view n : kKnownNames) names.try_emplace(key(n), KnownName{n});
        for (std::string_view n : kColourNames) names.try_emplace(key(n), KnownName{n});
        return names;
    }();
    return table;
}

const Curated* curated(u64 name) {
    const auto found = known_names().find(name);
    return found == known_names().end() ? nullptr : found->second.curated;
}

std::string hex(u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(v));
    return text;
}

std::string name_of(u64 name) {
    const auto found = known_names().find(name);
    return found == known_names().end() ? hex(name) : std::string(found->second.name);
}

// The panel's word for a colour handle whose name is known, or empty when the name is not a colour's.
std::string colour_role(std::string_view name) {
    const auto has = [&](std::string_view word) { return name.find(word) != std::string_view::npos; };
    if (!has("tint") && !has("color")) return {};
    if (has("emissive")) return "Glow color";
    if (has("rimlighting")) return "Rim color";
    if (has("transmittance")) return "Light-through color";
    return "Tint";
}

enum class ColourEvidence : u8 { None, Name, Flag, Values };

// Why a 3- or 4-float handle no curated row names may be a colour. Stock HDR glow tints reach the tens, so
// values alone count up to 64; a known name that is not a colour's always wins over the values.
ColourEvidence colour_evidence(u64 name, const MatPropHandle& h, std::span<const f32> v) {
    if (v.size() < 3 || !std::all_of(v.begin(), v.end(), [](f32 c) { return std::isfinite(c); })) return ColourEvidence::None;
    const std::string known = name_of(name);
    if (!known.starts_with("0x")) return colour_role(known).empty() ? ColourEvidence::None : ColourEvidence::Name;
    if (h.colorspace == 1) return ColourEvidence::Flag;
    const bool in_range = std::all_of(v.begin(), v.begin() + 3, [](f32 c) { return c >= 0.f && c <= 64.f; });
    return in_range ? ColourEvidence::Values : ColourEvidence::None;
}

// The handle's floats inside the blob, or nullptr when the handle cannot be read.
const MatPropHandle* readable(const MaterialResource& m, u64 name) {
    const MatPropHandle* h = m.find_property(name);
    if (h == nullptr || !h->valid() || h->size < 4 || h->size > 16 || h->size % 4 != 0 || h->offset % 4 != 0) return nullptr;
    if (h->offset / 4 + h->size / 4 > m.properties.size()) return nullptr;
    return h;
}

// A shader switch: stock stores these as the integer 1, never as float bits (material_author's
// normalmap.enabled, 287/287 on row 15452003B5EDFAB6/4), so a one-word handle holding 1 is one.
bool is_toggle_word(u32 word) { return word == 1u; }

constexpr std::string_view kToggleNames[] = {
    "layer0.emissive.enabled",         "layer0.emissive.applyvtxcolor", "layer0.emissive.fade.enablenear",
    "layer0.emissive.fade.enablefar",  "layer0.transmittance.enablefresnel", "layer0.normalmap.enabled",
};

bool is_toggle_name(u64 name) {
    static const std::array<u64, std::size(kToggleNames)> keys = [] {
        std::array<u64, std::size(kToggleNames)> hashed{};
        std::transform(std::begin(kToggleNames), std::end(kToggleNames), hashed.begin(), key);
        return hashed;
    }();
    return std::find(keys.begin(), keys.end(), name) != keys.end();
}

bool is_toggle(const MaterialResource& m, const MaterialFamily* family, u64 name, const MatPropHandle& h) {
    if (h.size != 4) return false;
    if (is_toggle_name(name)) return true;
    if (is_toggle_word(m.properties[h.offset / 4])) return true;
    if (family == nullptr) return false;
    const std::size_t word = h.offset / 4;
    const auto in_family = std::find_if(family->handles.begin(), family->handles.end(), [&](const auto& fh) { return fh.first == name; });
    return in_family != family->handles.end() && static_cast<u32>(in_family->second) == h.offset && word < family->properties.size() &&
           is_toggle_word(family->properties[word]);
}

Diagnostic refusal(std::string code, std::string message, std::string subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}
Diagnostic refusal(std::string code, std::string message, u64 subject) { return refusal(std::move(code), std::move(message), hex(subject)); }

bool route_one_ready(const MaterialResource& m, u64 name, u16 min_bytes) {
    const MatPropHandle* h = readable(m, name);
    return h != nullptr && h->size >= min_bytes;
}

std::optional<u64> first_handle(const MaterialResource& m, std::span<const std::string_view> names, u16 min_bytes) {
    for (std::string_view n : names) {
        if (route_one_ready(m, key(n), min_bytes)) return key(n);
    }
    return std::nullopt;
}

// A tintable input of `role`: overridable, with a map to start from (R2-4).
std::optional<u64> tintable_input(const MaterialResource& m, std::span<const ShaderInputInfo> inputs, InputRole role) {
    for (const ShaderInputInfo& input : inputs) {
        if (input.role == role && tint_base_texture(m, input).ok()) return static_cast<u64>(input.name);
    }
    return std::nullopt;
}

// F6: a dotted-layout material switches its COLOR emission with applyvtxcolor; without the field, COLOR
// reaches the glow exactly as P4's dependency table says.
bool vertex_colour_glow_on(const MaterialResource& m) {
    const MatPropHandle* h = readable(m, key("layer0.emissive.applyvtxcolor"));
    return h == nullptr || m.properties[h->offset / 4] != 0u;
}

constexpr std::string_view kGlowTints[] = {"layer0.emissive.tint", "layer0_emissive_tint_color"};
constexpr std::string_view kGlowStrengths[] = {"layer0.emissive.intensity", "layer0_emissive_intensity", "emissivescale"};

RouteChoice convert(std::string_view what) {
    return {Route::Convert, {}, "The " + std::string(what) + " needs this material converted to a standard colourable one."};
}

}  // namespace

MaterialRoutes material_routes(const MaterialResource& m, const MaterialFamily*, std::span<const ShaderInputInfo> row_inputs,
                               ColourUse row_colour) {
    const bool colour_drives_albedo = row_colour == ColourUse::Albedo || row_colour == ColourUse::Both;
    const bool colour_drives_glow = (row_colour == ColourUse::Emissive || row_colour == ColourUse::Both) && vertex_colour_glow_on(m);

    MaterialRoutes routes;
    const std::optional<u64> glow_strength = first_handle(m, kGlowStrengths, 4);

    if (route_one_ready(m, key("layer0.basecolor.tint"), 12)) {
        routes.colour = {Route::Handle, Symbol64{key("layer0.basecolor.tint")}, "Colour sets the material's tint."};
    } else if (const std::optional<u64> input = tintable_input(m, row_inputs, InputRole::Albedo)) {
        routes.colour = {Route::TextureTint, Symbol64{*input}, "Colour tints a copy of the material's base-colour texture."};
    } else if (colour_drives_albedo) {
        routes.colour = {Route::ColourSource, {}, "Colour comes from the mesh or prop colour, which this shader multiplies in."};
    } else {
        routes.colour = convert("colour");
    }

    const std::optional<u64> glow_tint = first_handle(m, kGlowTints, 12);
    if (glow_tint) {
        routes.glow_colour = {Route::Handle, Symbol64{*glow_tint}, "Glow colour sets the material's glow tint."};
    } else if (const std::optional<u64> input = glow_strength ? tintable_input(m, row_inputs, InputRole::Emissive) : std::nullopt) {
        routes.glow_colour = {Route::TextureTint, Symbol64{*input}, "Glow colour tints a copy of the material's glow texture."};
    } else if (colour_drives_glow) {
        routes.glow_colour = {Route::ColourSource, {}, "Glow colour comes from the mesh or prop colour, which this shader adds as glow."};
    } else {
        routes.glow_colour = convert("glow colour");
    }

    if (glow_strength) {
        routes.glow_strength = {Route::Handle, Symbol64{*glow_strength}, "Glow strength sets the material's glow intensity."};
    } else if (routes.glow_colour.route == Route::ColourSource) {
        routes.glow_strength = {Route::ColourSource, {}, "Glow strength follows the brightness of the mesh or prop colour."};
    } else {
        routes.glow_strength = convert("glow strength");
    }
    return routes;
}

Result<TintBase> tint_base_texture(const MaterialResource& m, const ShaderInputInfo& input) {
    const u64 name = static_cast<u64>(input.name);
    if (!input.overridable) {
        return std::vector<Diagnostic>{refusal("MAT.TINT.NOT_OVERRIDABLE",
                                               "Shader input " + hex(name) +
                                                   " is fixed by the shader (engineresource 1), so a material cannot replace its map; "
                                                   "use the material's colour or convert it instead.",
                                               name)};
    }
    // find_texture answers what the engine binds: nothing when bit 9 is clear, whatever the map holds.
    if (const u64* bound = m.find_texture(name); bound != nullptr && *bound != 0 && *bound != ~u64{0}) {
        return TintBase{*bound, TintBaseSource::Binding};
    }
    if (input.element_default != 0 && input.element_default != ~u64{0}) {
        return TintBase{input.element_default, TintBaseSource::ElementDefault};
    }
    return std::vector<Diagnostic>{refusal("MAT.TINT.NO_MAP",
                                           "Neither the material nor its shader binds a texture to input " + hex(name) +
                                               ", so there is no map to tint; bind a texture to it first.",
                                           name)};
}

std::vector<PropertyInfo> material_properties(const MaterialResource& m, const MaterialFamily* family) {
    std::vector<PropertyInfo> rows;
    std::vector<u64> shown;
    for (const Curated& c : kCurated) {
        const u64 name = key(c.name);
        const MatPropHandle* h = readable(m, name);
        if (h == nullptr) continue;
        const bool label_taken = std::any_of(rows.begin(), rows.end(), [&](const PropertyInfo& r) { return r.label == c.label; });
        if (label_taken) continue;
        PropertyInfo row;
        row.name = Symbol64{name};
        row.label = std::string(c.label);
        row.control = c.control;
        row.count = static_cast<u8>(h->size / 4);
        for (u8 i = 0; i < row.count; ++i) row.value[i] = std::bit_cast<f32>(m.properties[h->offset / 4 + i]);
        row.min = c.min;
        row.max = c.max;
        row.log_scale = c.log_scale;
        rows.push_back(std::move(row));
        shown.push_back(name);
    }
    int unnamed_colours = 0;
    for (const auto& [name, handle] : m.prop_handles) {
        if (std::find(shown.begin(), shown.end(), name) != shown.end()) continue;
        const MatPropHandle* h = readable(m, name);
        if (h == nullptr) continue;
        PropertyInfo row;
        row.name = Symbol64{name};
        row.label = name_of(name);
        row.raw_label = row.label;
        row.count = static_cast<u8>(h->size / 4);
        for (u8 i = 0; i < row.count; ++i) row.value[i] = std::bit_cast<f32>(m.properties[h->offset / 4 + i]);
        const ColourEvidence evidence = curated(name) == nullptr ? colour_evidence(name, *h, std::span(row.value.data(), row.count))
                                                                  : ColourEvidence::None;
        if (is_toggle(m, family, name, *h)) {
            row.control = PropertyControl::ReadOnly;
            row.read_only_reason = "This switch picks the shader's own variant, so it can't be changed here.";
        } else if (evidence != ColourEvidence::None) {
            row.control = PropertyControl::ColourGuess;
            const std::string role = colour_role(row.raw_label);
            if (role.empty()) {
                row.label = "Color " + std::to_string(++unnamed_colours);
            } else {
                row.label = role;
                for (int n = 2; std::any_of(rows.begin(), rows.end(), [&](const PropertyInfo& r) { return r.label == row.label; }); ++n) {
                    row.label = role + " " + std::to_string(n);
                }
            }
            switch (evidence) {
                case ColourEvidence::Name: row.hint = "The shader uses this as the material's " + role + "."; break;
                case ColourEvidence::Flag: row.hint = "The game's material tool marks this as a color; its role has no name in the game files."; break;
                default:
                    row.hint = "Guessed from its values, which fit a color. It may be something else: if an edit changes "
                               "nothing you expect, use Reset.";
                    break;
            }
        } else {
            row.control = PropertyControl::Advanced;
        }
        if (const Curated* c = curated(name)) {
            row.min = c->min;
            row.max = c->max;
            row.log_scale = c->log_scale;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::optional<std::array<f32, 4>> read_param(const MaterialResource& m, Symbol64 name) {
    const MatPropHandle* h = readable(m, static_cast<u64>(name));
    if (h == nullptr) return std::nullopt;
    std::array<f32, 4> value{};
    for (u32 i = 0; i < h->size / 4u; ++i) value[i] = std::bit_cast<f32>(m.properties[h->offset / 4 + i]);
    return value;
}

bool material_is_dynamic(const MaterialResource& m) noexcept { return (m.flags & kDynamicFlag) != 0; }

Status apply_material_params(MaterialResource& m, std::span<const model::MaterialParam> params) {
    Status status;
    if (params.empty()) return status;
    struct Write {
        std::size_t        first;
        u8                 count;
        std::array<f32, 4> value;
    };
    std::vector<Write> writes;
    for (const model::MaterialParam& p : params) {
        const u64 name = static_cast<u64>(p.name);
        const std::string label = name_of(name);
        if (p.count < 1 || p.count > 4) {
            status.add(refusal("MAT.PARAM.COUNT", "Property " + label + " is given " + std::to_string(p.count) +
                                                      " values; a material property holds 1 to 4.",
                               name));
            continue;
        }
        const MatPropHandle* h = readable(m, name);
        if (h == nullptr) {
            status.add(refusal("MAT.PARAM.UNKNOWN", "This material has no property " + label + "; pick one the material carries.", name));
            continue;
        }
        if (h->size != p.count * 4u) {
            status.add(refusal("MAT.PARAM.COUNT", "Property " + label + " holds " + std::to_string(h->size / 4) + " values, but the edit gives " +
                                                      std::to_string(p.count) + ".",
                               name));
            continue;
        }
        if (is_toggle(m, nullptr, name, *h)) {
            status.add(refusal("MAT.PARAM.READ_ONLY", "Property " + label + " is a shader switch, which can't be changed here.", name));
            continue;
        }
        const Curated* c = curated(name);
        std::array<f32, 4> value = p.value;
        bool unwritable = false;
        bool clamped = false;
        for (u8 i = 0; i < p.count; ++i) {
            f32& v = value[i];
            const bool in_range = std::isfinite(v) && (c == nullptr || (v >= c->min && (c->max_is_soft || v <= c->max)));
            if (in_range) continue;
            char text[160];
            if (c != nullptr && std::isfinite(v) && !g_mutant_param_range_refused) {
                v = v < c->min ? c->min : c->max;
                clamped = true;
                continue;
            }
            if (c != nullptr && std::isfinite(v)) {
                std::snprintf(text, sizeof text, " value %g is outside %g..%g.", v, c->min, c->max);
            } else {
                std::snprintf(text, sizeof text, " value %g is not a number.", v);
            }
            status.add(refusal("MAT.PARAM.RANGE", "Property " + label + text, name));
            unwritable = true;
            break;
        }
        if (unwritable) continue;
        if (clamped) {
            char text[160];
            std::snprintf(text, sizeof text, " was outside %g..%g, so the nearest value in that range was used.", c->min, c->max);
            status.add({Severity::Info, "MAT.PARAM.CLAMPED", "Property " + label + text, hex(name), {}});
        }
        writes.push_back({h->offset / 4u, p.count, value});
    }
    if (!status.ok()) return status;
    for (const Write& w : writes) {
        for (u8 i = 0; i < w.count; ++i) m.properties[w.first + i] = std::bit_cast<u32>(w.value[i]);
    }
    return status;
}

Result<std::vector<u8>> lower_material_edit(const model::MaterialEditBody& edit, std::span<const u8> stock,
                                            const TextureNameOf& texture_name_of) {
    const u64 base = static_cast<u64>(edit.base);
    MaterialReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(stock.begin(), stock.end()), error)) {
        return std::vector<Diagnostic>{refusal("MAT.EDIT.BASE_UNREADABLE", "The stock material " + hex(base) + " could not be read: " + error, base)};
    }
    MaterialResource m = reader.resource();
    const Status applied = apply_material_params(m, edit.params);
    if (!applied.ok()) return std::vector<Diagnostic>(applied.diagnostics().begin(), applied.diagnostics().end());

    auto bind = [&m](u64 input, u64 texture) {
        const auto at = std::find_if(m.texture_bindings.begin(), m.texture_bindings.end(), [&](const auto& b) { return b.first == input; });
        if (at != m.texture_bindings.end()) at->second = texture;
        else m.texture_bindings.emplace_back(input, texture);
    };
    for (const auto& [input, texture] : edit.stock_textures) bind(static_cast<u64>(input), static_cast<u64>(texture));
    for (const model::TextureBinding& b : edit.textures) {
        const std::optional<u64> name = texture_name_of ? texture_name_of(b.texture) : std::nullopt;
        if (!name) {
            return std::vector<Diagnostic>{refusal("MAT.EDIT.TEXTURE_UNNAMED",
                                                   "The texture bound to input " + hex(static_cast<u64>(b.input_name)) + " of material " + hex(base) +
                                                       " is not a Document texture with a name; re-bind it.",
                                                   base)};
        }
        bind(static_cast<u64>(b.input_name), *name);
    }
    if (!edit.stock_textures.empty() || !edit.textures.empty()) {
        // Both the engine's lookup and the flag test read the map only with bit 9 set (F11).
        m.flags |= 0x200u;
        std::sort(m.texture_bindings.begin(), m.texture_bindings.end(), [](const auto& a, const auto& b) { return signed64_less(a.first, b.first); });
    }
    return encode_material_resource(m);
}

}  // namespace echo::codecs
