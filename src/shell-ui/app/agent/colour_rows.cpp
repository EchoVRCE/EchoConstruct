#include "agent/colour_rows.hpp"

#include <algorithm>
#include <cmath>

namespace echo::agent {
namespace {

f32 linear_to_srgb(f32 c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}


Json triple(const std::array<f32, 3>& v, int decimals = 3) {
    Json a = Json::array();
    for (const f32 c : v) a.push(num(c, decimals));
    return a;
}

std::string_view route_name(codecs::Route r) {
    switch (r) {
        case codecs::Route::Handle: return "param";
        case codecs::Route::TextureTint: return "tint";
        case codecs::Route::ColourSource: return "source";
        case codecs::Route::Convert: return "convert";
        case codecs::Route::None: break;
    }
    return "none";
}

Json route_json(const codecs::RouteChoice& r) {
    Json out = Json::object();
    out.set("route", std::string(route_name(r.route)));
    if (r.route != codecs::Route::None) set_id(out, "via", HexKey(static_cast<u64>(r.handle_or_input)), IdKind::Field);
    if (!r.why.empty()) out.set("why", r.why);
    return out;
}

std::string_view role_name(codecs::InputRole r) {
    switch (r) {
        case codecs::InputRole::Albedo: return "albedo";
        case codecs::InputRole::Normal: return "normal";
        case codecs::InputRole::Surface: return "surface";
        case codecs::InputRole::Emissive: return "emissive";
        case codecs::InputRole::Opacity: return "opacity";
        case codecs::InputRole::Unknown: break;
    }
    return "unknown";
}

std::string_view source_kind_name(bakes::ColourSourceKind k) {
    switch (k) {
        case bakes::ColourSourceKind::MaterialTint: return "material_tint";
        case bakes::ColourSourceKind::MaterialGlow: return "material_glow";
        case bakes::ColourSourceKind::Texture: return "texture";
        case bakes::ColourSourceKind::VertexColour: return "vertex";
        case bakes::ColourSourceKind::ScriptTeam: return "script_team";
        case bakes::ColourSourceKind::InstanceColour: return "instance";
        case bakes::ColourSourceKind::Look: return "look";
    }
    return "unknown";
}

std::string_view term_name(bakes::ColourTerm t) {
    switch (t) {
        case bakes::ColourTerm::Albedo: return "albedo";
        case bakes::ColourTerm::Emission: return "emission";
        case bakes::ColourTerm::Screen: return "screen";
    }
    return "unknown";
}

}  // namespace

ColourHsv hsv_of_srgb(const std::array<f32, 3>& srgb) noexcept {
    const f32 r = std::clamp(srgb[0], 0.0f, 1.0f), g = std::clamp(srgb[1], 0.0f, 1.0f), b = std::clamp(srgb[2], 0.0f, 1.0f);
    const f32 hi = std::max({r, g, b}), lo = std::min({r, g, b}), span = hi - lo;
    ColourHsv out{0.0f, hi > 0.0f ? span / hi : 0.0f, hi};
    if (span <= 0.0f) return out;
    f32 h = hi == r ? (g - b) / span : hi == g ? 2.0f + (b - r) / span : 4.0f + (r - g) / span;
    h *= 60.0f;
    if (h < 0.0f) h += 360.0f;
    out.hue = h >= 360.0f ? 0.0f : h;
    return out;
}

ColourHsv hsv_of_linear(const std::array<f32, 3>& linear) noexcept {
    std::array<f32, 3> c = linear;
    const f32 peak = std::max({c[0], c[1], c[2]});
    if (peak > 1.0f) for (f32& v : c) v /= peak;
    return hsv_of_srgb({linear_to_srgb(c[0]), linear_to_srgb(c[1]), linear_to_srgb(c[2])});
}

void add_colour(Json& row, const std::array<f32, 3>& linear) {
    std::array<f32, 3> scaled = linear;
    const f32 peak = std::max({scaled[0], scaled[1], scaled[2]});
    if (peak > 1.0f) for (f32& v : scaled) v /= peak;
    const ColourHsv hsv = hsv_of_linear(linear);
    // Six decimals: written back, these numbers are the stored colour again (three would move a dark channel by percents).
    row.set("linear", triple(linear, 6));
    row.set("srgb", triple({linear_to_srgb(scaled[0]), linear_to_srgb(scaled[1]), linear_to_srgb(scaled[2])}));
    row.set("hue", num(hsv.hue, 1));
    row.set("sat", num(hsv.sat, 3));
    row.set("val", num(hsv.val, 3));
}

Json colour_json(const std::array<f32, 3>& linear) {
    Json out = Json::object();
    add_colour(out, linear);
    return out;
}

KeyText material_handle(const codecs::MaterialRef& ref) { return KeyText("mat:", HexKey(ref.stock), IdKind::Material); }
KeyText texture_handle(u64 key) { return socket_key(ui::SocketId{ui::SocketKeyKind::Tex, key}); }

namespace {
// ui::parse_socket_id's prefixes, by SocketKeyKind; the hexfix golden checks ui::spells agrees with every one.
constexpr std::string_view kSocketPrefixes[] = {"param:", "tex:", "map:"};
constexpr IdKind           kSocketKinds[]    = {IdKind::Field, IdKind::Texture, IdKind::Texture};
}  // namespace

KeyText socket_key(const ui::SocketId& id) {
    const auto kind = static_cast<std::size_t>(id.kind);
    return KeyText(kSocketPrefixes[kind], HexKey(id.value), kSocketKinds[kind]);
}

void set_socket_id(Json& obj, std::string_view key, const ui::SocketId& id, IdKind kind) {
    set_id(obj, key, HexKey(id.value), kind, kSocketPrefixes[static_cast<std::size_t>(id.kind)]);
}

Json material_row(const ui::EditorController::PanelMaterial& m) {
    Json row = Json::object();
    set_id(row, "ref", HexKey(m.ref.stock), IdKind::Material, "mat:");
    row.set("name", m.name);
    row.set("edited", m.ref.document.has_value());
    Json routes = Json::object();
    routes.set("colour", route_json(m.routes.colour));
    routes.set("glow_colour", route_json(m.routes.glow_colour));
    routes.set("glow_strength", route_json(m.routes.glow_strength));
    row.set("routes", std::move(routes));
    Json colours = Json::array(), strengths = Json::array();
    for (const codecs::PropertyInfo& p : m.properties) {
        Json prop = Json::object();
        set_id(prop, "param", HexKey(static_cast<u64>(p.name)), IdKind::Field);
        prop.set("label", p.label);
        if (p.control == codecs::PropertyControl::Colour || p.control == codecs::PropertyControl::ColourGuess) {
            if (!p.read_only_reason.empty()) prop.set("read_only", p.read_only_reason);
            add_colour(prop, {p.value[0], p.value[1], p.value[2]});
            colours.push(std::move(prop));
        } else if (p.control == codecs::PropertyControl::Strength || p.control == codecs::PropertyControl::Slider) {
            prop.set("value", num(p.value[0], 3));
            strengths.push(std::move(prop));
        }
    }
    row.set("colours", std::move(colours));
    row.set("strengths", std::move(strengths));
    Json inputs = Json::array();
    for (const codecs::ShaderInputInfo& in : m.inputs) {
        Json input = Json::object();
        set_id(input, "input", HexKey(static_cast<u64>(in.name)), IdKind::Field);
        input.set("role", std::string(role_name(in.role)));
        input.set("overridable", in.overridable);
        const auto tint = std::ranges::find(m.tints, in.name, &model::TextureTint::input);
        if (tint != m.tints.end()) {
            Json t = colour_json({tint->tint.r, tint->tint.g, tint->tint.b});
            t.set("mode", tint->mode == model::TintMode::Recolour ? "recolour" : tint->mode == model::TintMode::HueShift ? "hue_shift" : "multiply");
            if (tint->mode == model::TintMode::HueShift) {
                Json h = Json::object();
                Json from = Json::array();
                from.push(tint->hue.from_lo);
                from.push(tint->hue.from_hi);
                h.set("from", std::move(from));
                h.set("to", tint->hue.to);
                h.set("sat_scale", tint->hue.sat_scale);
                h.set("feather", tint->hue.feather);
                t.set("hue_shift", std::move(h));
            }
            input.set("tint", std::move(t));
        }
        inputs.push(std::move(input));
    }
    row.set("inputs", std::move(inputs));
    row.set("users", static_cast<u64>(m.users));
    row.set("users_in_ids", static_cast<u64>(m.selected_users));
    row.set("dynamic", m.dynamic);
    if (!m.locked.empty()) row.set("locked", m.locked);
    return row;
}

Json colour_source_row(const bakes::ColourSource& s) {
    Json row = Json::object();
    row.set("kind", std::string(source_kind_name(s.kind)));
    row.set("term", std::string(term_name(s.term)));
    row.set("drives", s.drives);
    row.set("label", s.label);
    if (!s.note.empty()) row.set("note", s.note);
    add_colour(row, {s.value[0], s.value[1], s.value[2]});
    row.set("alpha", num(s.value[3], 3));
    if (s.material) set_id(row, "material", HexKey(s.material->stock), IdKind::Material, "mat:");
    if (s.script_var) {
        Json script = Json::object();
        set_id(script, "component", HexKey(static_cast<u64>(s.script_var->component)), IdKind::Object);
        set_id(script, "variable", HexKey(s.script_var->variable), IdKind::Field);
        script.set("space", s.script_var->space == bakes::ScriptColourSpace::Gamma ? "gamma" : "linear");
        row.set("script", std::move(script));
    }
    return row;
}

bakes::ShadersetBytes shaderset_reader(const ui::EditorController& c) {
    return [&c](u64 shaderset, std::vector<u8>& out) { return c.shaderset_bytes(shaderset, out); };
}

}  // namespace echo::agent
