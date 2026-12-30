// The Light section of Details, for one light or many. Every edit writes to all the selected lights it applies to and is
// one undo step; a value they do not share shows as Mixed. The fog a light glows in is the map's (Map settings).
#include "details_sections.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/renderer/material_scene.hpp>
#include <ui/light_defaults.hpp>
#include <ui/light_groups.hpp>
#include <ui/shell_layout.hpp>
#include <ui/sun_reach.hpp>

#include <ui/object_names.hpp>

#include "colour_field.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using Fields = model::LightFields;
using Edit = std::function<void(Fields&)>;

struct LightsView {
    std::vector<LightId>         ids;   // the last picked one first
    u64                          generation{~u64{0}}, revision{~u64{0}};
    std::vector<Fields>          fields;   // beside ids
    std::vector<model::LightUse> uses;
    std::vector<std::string>     notes;    // what stops these lights from working as expected
    std::string                  summary;
    std::string                  owner;    // the object a single light moves with; "" is none
    bool                         attached{};
};
LightsView g_view;

// A value being dragged on one light: shown in the map without waiting for the release.
struct LiveDrag {
    std::optional<LightId> id;
    Fields                 before;
    std::size_t            undo_depth{};
    int                    frame{};
};
LiveDrag g_live;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), d.message);
}

bool has_reach(const Fields& f) { return f.kind != LightKind::Directional; }
bool is_spot(const Fields& f) { return f.kind == LightKind::Spot; }
bool is_sun(const Fields& f) { return f.sun; }

const char* kind_name(const Fields& f) { return is_spot(f) ? "Spotlight" : has_reach(f) ? "All around" : f.sun ? "Sun" : "Sunlight"; }

std::string summary_of(const std::vector<Fields>& all) {
    if (all.empty()) return {};
    const auto same = [&](auto get) { return std::ranges::all_of(all, [&](const Fields& f) { return get(f) == get(all.front()); }); };
    if (!same([](const Fields& f) { return f.kind; })) return "Mixed";
    std::string text = kind_name(all.front());
    if (has_reach(all.front()) && same([](const Fields& f) { return f.range; })) {
        char reach[32];
        std::snprintf(reach, sizeof reach, ", %.4g m", all.front().range);
        text += reach;
    }
    return text;
}

// The placed models a mask leaves out: a light reaches a model only when their light groups meet.
struct Missed {
    std::size_t still{}, still_missed{}, moving{}, moving_missed{};
};
Missed missed_by(const model::Document& doc, u32 mask) {
    const CsNameHash still = codecs::system_of_type("CStaticInstanceModelCRWin10");
    const CsNameHash moving = codecs::system_of_type("CInstanceModelCRWin10");
    Missed           out;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            const bool is_still = c.system == still;
            if (!is_still && c.system != moving) continue;
            const Result<model::FieldRef> ref = model::FieldAccess::resolve(c.system, "LightMaskBitFlags");
            const model::FieldValue*      value = ref.has_value() ? model::FieldAccess::read(c, ref.value()) : nullptr;
            const u32*                    own = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
            const bool                    missed = (mask & (own != nullptr ? *own : 0xFFFFu) & 0xFFFFu) == 0;
            ++(is_still ? out.still : out.moving);
            if (missed) ++(is_still ? out.still_missed : out.moving_missed);
        }
    }
    return out;
}

std::string count_line(const char* format, std::size_t part, std::size_t whole) {
    char text[200];
    std::snprintf(text, sizeof text, format, part, whole);
    return text;
}

void sun_notes(const model::Document& doc, const model::SceneLight& light, const Fields& f, std::vector<std::string>& notes) {
    if (!f.sun) {
        notes.emplace_back("Only the map's sun lights still objects. This light reaches objects that can move.");
        return;
    }
    const Missed missed = missed_by(doc, f.light_mask);
    const Result<codecs::SceneLightTable> lowered = codecs::lower_scene_lights(doc);
    // The game's own sun misses what the level's makers meant it to miss.
    const bool as_shipped = lowered.has_value() && lowered.value().sun_slot && !lowered.value().sun_edited;
    if (!as_shipped && missed.still_missed != 0) notes.push_back(count_line("This sun misses %zu of %zu still objects. Turn on what it should light below.", missed.still_missed, missed.still));
    if (!as_shipped && missed.moving_missed != 0) notes.push_back(count_line("This sun misses %zu of %zu objects that can move. Turn on what it should light below.", missed.moving_missed, missed.moving));
    if (!ui::new_statics_the_sun_misses(doc).empty()) notes.emplace_back("Objects you added get no light from this sun until Still objects is on.");
    if (as_shipped && missed.still_missed < missed.still) {
        notes.push_back(ui::plain_light_name(light.name) + " still lights only the objects the original level chose. Change what it lights up and it lights all of them.");
    }
}

void read_notes(Shell& s, const std::vector<const model::SceneLight*>& lights) {
    g_view.notes.clear();
    const std::size_t off = static_cast<std::size_t>(std::ranges::count_if(lights, [](const model::SceneLight* l) { return model::starts_off(*l); }));
    if (off == 1 && lights.size() == 1) g_view.notes.emplace_back("The game never turns this light on.");
    else if (off != 0) g_view.notes.push_back(count_line("The game never turns on %zu of these %zu lights.", off, lights.size()));
    if (lights.size() != 1) return;

    const model::Document&   doc = s.session().document();
    const model::SceneLight& light = *lights.front();
    const Fields&            f = g_view.fields.front();
    if (!has_reach(f)) return sun_notes(doc, light, f, g_view.notes);
    if (s.renderer == nullptr || model::use_of(light) == model::LightUse::BakedOnly) return;
    const Result<Trs> world = model::light_world_pose(doc, light);
    if (!world.has_value()) return;
    const std::size_t blind =
        render::placements_without_live_lights(s.renderer->live_scene().mesh(), s.renderer->material_scene(), world.value().pos, f.range).size();
    if (blind != 0) {
        g_view.notes.push_back(count_line(blind == 1 ? "%zu object near it only shows this light after Finish lighting."
                                                     : "%zu objects near it only show this light after Finish lighting.", blind, 0));
    }
}

// Reads the lights again after an edit or another pick, not every frame.
const LightsView& view(Shell& s, const DetailsTarget& target) {
    LightsView& v = g_view;
    const bool same_ids = std::ranges::equal(v.ids, target.lights);
    if (same_ids && v.generation == s.controller.document_generation() && v.revision == s.controller.edit_revision()) return v;
    v.generation = s.controller.document_generation();
    v.revision = s.controller.edit_revision();
    v.ids.assign(target.lights.begin(), target.lights.end());

    std::unordered_map<LightId, const model::SceneLight*> by_id;
    for (const model::SceneLight& light : s.session().document().lights) by_id.emplace(light.id, &light);
    std::vector<const model::SceneLight*> lights;
    v.fields.clear();
    v.uses.clear();
    for (const LightId id : v.ids) {
        const auto found = by_id.find(id);
        if (found == by_id.end()) continue;
        lights.push_back(found->second);
        v.fields.push_back(model::read_fields(*found->second));
        v.uses.push_back(model::use_of(*found->second));
    }
    if (g_live.id && v.ids.size() == 1 && v.ids.front() == *g_live.id && !v.fields.empty()) {
        v.fields.front() = g_live.before;   // the fields keep the value from before the drag as their start
        return v;                           // the notes walk the map: not on every frame of a drag
    }
    v.summary = summary_of(v.fields);
    v.owner.clear();
    v.attached = lights.size() == 1 && lights.front()->attached_to.has_value();
    if (v.attached) {
        const u32 row = s.session().hierarchy().index_of(*lights.front()->attached_to);
        v.owner = row < s.outline.size() ? s.outline[row].label : "An object that is gone";
    }
    read_notes(s, lights);
    return v;
}

void drop_live() { g_live = {}; }

// A drag whose field is no longer drawn (its section was closed, another light was picked) keeps what it reached.
void settle_live(Shell& s, const DetailsTarget& target) {
    if (!g_live.id) return;
    const bool still_here = target.lights.size() == 1 && target.lights.front() == *g_live.id && g_live.frame >= ImGui::GetFrameCount() - 1;
    if (still_here) return;
    s.controller.end_light_edit();
    drop_live();
    g_view.revision = ~u64{0};
}

void change(Shell& s, const Edit& edit, const char* what, std::optional<model::LightUse> use = std::nullopt) {
    report(s, s.controller.edit_lights(g_view.ids, edit, use, what));
}

void follow(Shell& s, FieldState state, const Edit& edit, const char* what) {
    if (state == FieldState::Idle) return;
    if (state == FieldState::Preview) {
        if (g_view.ids.size() != 1 || g_view.fields.empty()) return;   // many lights change when the mouse is let go
        if (!g_live.id) {
            s.controller.end_light_edit();
            g_live = {g_view.ids.front(), g_view.fields.front(), s.session().commands().undo_depth(), 0};
        }
        g_live.frame = ImGui::GetFrameCount();
        Fields now = g_live.before;
        edit(now);
        report(s, s.controller.set_light_fields(*g_live.id, now));
        return;
    }
    if (!g_live.id) {
        if (state == FieldState::Final) change(s, edit, what);
        return;
    }
    if (state == FieldState::Final) {
        Fields now = g_live.before;
        edit(now);
        report(s, s.controller.set_light_fields(*g_live.id, now));
    }
    s.controller.end_light_edit();
    if (state == FieldState::Cancelled && s.session().commands().undo_depth() > g_live.undo_depth) s.controller.undo();
    drop_live();
    g_view.revision = ~u64{0};
}

// ---- One value of the lights `applies` picks, or nothing when they differ

using Applies = bool (*)(const Fields&);
bool any_light(const Fields&) { return true; }

template <class Get>
auto shared(const std::vector<Fields>& all, Applies applies, Get get) -> std::optional<decltype(get(all.front()))> {
    std::optional<decltype(get(all.front()))> value;
    for (const Fields& f : all) {
        if (!applies(f)) continue;
        const auto own = get(f);
        if (value && !(*value == own)) return std::nullopt;
        value = own;
    }
    return value;
}

std::optional<Rgb> shared_colour(const std::vector<Fields>& all) {
    for (const Fields& f : all) {
        const Rgb& a = f.colour_linear;
        const Rgb& b = all.front().colour_linear;
        if (a.r != b.r || a.g != b.g || a.b != b.b) return std::nullopt;
    }
    return all.empty() ? std::nullopt : std::optional<Rgb>(ui::linear_to_srgb(all.front().colour_linear));
}

using Settle = void (*)(Fields&);   // keeps the other values of the light in step
void number_row(Shell& s, const ui::UserLabel& label, f32 Fields::* value, const NumberSpec& spec, Applies applies, const char* tip, const char* what,
                Settle settle = nullptr) {
    const std::optional<f32> now = shared(g_view.fields, applies, [&](const Fields& f) { return f.*value; });
    NumberEdit edit;
    number_field(label, now ? std::optional<double>(*now) : std::nullopt, spec, edit);
    const FieldState state = field_state();
    if (tip != nullptr) item_tooltip(tip);
    follow(s, state, [=](Fields& f) {
        if (!applies(f)) return;
        f.*value = static_cast<f32>(edit.on(f.*value));
        if (settle != nullptr) settle(f);
    }, what);
}

void switch_row(Shell& s, const ui::UserLabel& label, bool Fields::* value, Applies applies, const char* tip, const char* what) {
    bool now = false;
    const bool clicked = switch_field(label, shared(g_view.fields, applies, [&](const Fields& f) { return f.*value; }), now);
    if (tip != nullptr) item_tooltip(tip);
    if (clicked) change(s, [=](Fields& f) { if (applies(f)) f.*value = now; }, what);
}

void group_row(Shell& s, const ui::UserLabel& label, u32 bits, const char* tip) {
    // Part of a group reads as Mixed, as lights that differ do.
    std::optional<bool> shown;
    for (std::size_t i = 0; i < g_view.fields.size(); ++i) {
        const u32 own = g_view.fields[i].light_mask & bits;
        if (own != 0 && own != bits) { shown.reset(); break; }
        if (i > 0 && shown != (own == bits)) { shown.reset(); break; }
        shown = own == bits;
    }
    bool now = false;
    const bool clicked = switch_field(label, shown, now);
    if (tip != nullptr) item_tooltip(tip);
    if (clicked) change(s, [=](Fields& f) { f.light_mask = (now ? f.light_mask | bits : f.light_mask & ~bits) & 0xFFFFu; }, "Change what a light lights up");
}

std::string hex_text(u64 value, int digits) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%0*llX", digits, static_cast<unsigned long long>(value));
    return text;
}

// All 16 groups at once, as the hex number the game stores: the switches above cover them four parts at a time.
void group_number_row(Shell& s) {
    const std::optional<u32> now = shared(g_view.fields, any_light, [](const Fields& f) { return f.light_mask; });
    std::string              text = now ? hex_text(*now, 4) : std::string();
    const bool               typed = text_field(kit::label("Group number"), text, "Mixed");
    item_tooltip("ux2.light.group_number");
    if (!typed) return;
    const std::string_view digits = text.starts_with("0x") || text.starts_with("0X") ? std::string_view(text).substr(2) : std::string_view(text);
    u32                    mask = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), mask, 16);
    if (error != std::errc{} || end != digits.data() + digits.size() || mask > 0xFFFFu) return refuse_field("Type a number from 0 to FFFF.");
    change(s, [mask](Fields& f) { f.light_mask = mask; }, "Change what a light lights up");
}

void script_id_row(Shell& s) {
    if (g_view.ids.size() != 1) return;
    const auto& lights = s.session().document().lights;
    const auto  light = std::ranges::find(lights, g_view.ids.front(), &model::SceneLight::id);
    if (light == lights.end()) return;
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), "Id in scripts");
    ImGui::SameLine(px(110));
    copyable_text("##script_id", hex_text(model::light_engine_id(*light), 16));
    item_tooltip("ux2.light.script_id");
}

constexpr u32 group_bits(std::size_t i) { return static_cast<u32>(ui::kLightGroupItems[i].value); }

void change_kind(Fields& f, LightKind kind) {
    f.kind = kind;
    if (kind != LightKind::Directional) f.sun = false;
    if (kind != LightKind::Spot) f.live_shadow = false;
}

void owner_row(Shell& s, bool locked) {
    if (g_view.ids.size() != 1) return;
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), "Moves with");
    ImGui::SameLine(px(110));
    kit::BeginDisabled(locked, "why.object.locked");
    const std::string name = (g_view.attached ? g_view.owner : std::string("Nothing")) + "###owner";
    if (kit::Button(ui::shown_text(name.c_str()))) {
        ChooseSpec spec;
        spec.title = "What should this light move with?";
        spec.empty = "There are no objects in this map yet.";
        const auto& actors = s.session().document().actors;
        for (u32 i = 0; i < s.outline.size() && i < actors.size(); ++i) spec.rows.push_back({static_cast<u64>(actors[i].id), s.outline[i].label, {}, nullptr});
        spec.on_pick = [id = g_view.ids.front()](Shell& shell, u64 key) { report(shell, shell.controller.attach_light(id, static_cast<ActorId>(key))); };
        choose(s, std::move(spec));
    }
    item_tooltip("ux2.light.owner");
    if (g_view.attached) {
        ImGui::SameLine();
        if (kit::Button("Let go", kit::Kind::Tertiary)) report(s, s.controller.attach_light(g_view.ids.front(), std::nullopt));
    }
    kit::EndDisabled();
}

void sun_row(Shell& s) {
    if (g_view.ids.size() != 1 || has_reach(g_view.fields.front())) return;
    bool now = false;
    const bool clicked = switch_field(kit::label("This is the map's sun"), g_view.fields.front().sun, now);
    item_tooltip("ux2.light.sun");
    if (!clicked) return;
    Fields f = g_view.fields.front();
    f.sun = now;
    f.live_shadow = now;
    s.controller.end_light_edit();
    report(s, s.controller.set_light_fields(g_view.ids.front(), f));   // takes the role from the old sun in the same step
    s.controller.end_light_edit();
}

void use_row(Shell& s) {
    constexpr ui::UserText kUses[] = {"While playing and finished", "While playing only", "Finished lighting only"};
    std::optional<int> shown;
    if (!g_view.uses.empty() && std::ranges::all_of(g_view.uses, [](model::LightUse u) { return u == g_view.uses.front(); })) shown = static_cast<int>(g_view.uses.front());
    int now = 0;
    const bool picked = choice_field(kit::label("Light is"), kUses, shown, now);
    item_tooltip("ux2.light.use");
    if (!picked) return;
    const auto use = static_cast<model::LightUse>(now);
    if (use == model::LightUse::BakedOnly && std::ranges::any_of(g_view.fields, [](const Fields& f) { return !has_reach(f); })) {
        refuse_field("Sunlight always shines while playing.");
        return;
    }
    change(s, {}, "Change what a light is used for", use);
}

}  // namespace

std::string details_light_summary(Shell& s, const DetailsTarget& target) { return view(s, target).summary; }

void draw_details_light(Shell& s, const DetailsTarget& target) {
    settle_live(s, target);
    const std::vector<Fields>& all = view(s, target).fields;
    if (all.empty()) return;
    for (const std::string& note : g_view.notes) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", note.c_str()));
        ImGui::PopStyleColor();
    }
    kit::BeginDisabled(target.locked, "why.object.locked");

    Rgb picked{};
    const FieldState colour = colour_field(kit::label("Colour"), shared_colour(all), light_colours(), picked);
    follow(s, colour, [linear = ui::srgb_to_linear(picked)](Fields& f) { f.colour_linear = linear; }, "Change light colour");

    const std::optional<f32> brightness = shared(all, any_light, [](const Fields& f) { return f.intensity; });
    const int decimals = !brightness || *brightness >= 100.f ? 0 : *brightness >= 10.f ? 1 : 2;   // one pull covers 0.01 to thousands
    number_row(s, kit::label("Brightness"), &Fields::intensity, {.min = 0, .max = 1e30, .decimals = decimals}, any_light, "ux2.light.brightness", "Change light brightness");

    const bool some_reach = std::ranges::any_of(all, has_reach);
    const bool some_spot = std::ranges::any_of(all, is_spot);
    if (some_reach) {
        const std::optional<f32> range = shared(all, has_reach, [](const Fields& f) { return f.range; });
        NumberEdit edit;
        number_field(kit::label("Reach"), range ? std::optional<double>(*range) : std::nullopt, {.min = 0.05, .max = 1000, .unit = "m"}, edit);
        const FieldState state = field_state();
        item_tooltip("ux2.light.reach");
        follow(s, state, [edit](Fields& f) {
            if (!has_reach(f)) return;
            const bool together = f.fade_range == f.range;   // the fade follows the reach until it is set apart
            f.range = static_cast<f32>(edit.on(f.range));
            if (together) f.fade_range = f.range;
        }, "Change light reach");
    }

    constexpr ui::UserText kKinds[] = {"All around", "Spotlight", "Sunlight"};
    const std::optional<int> kind = shared(all, any_light, [](const Fields& f) { return static_cast<int>(f.kind); });
    int next_kind = 0;
    if (choice_field(kit::label("Kind"), kKinds, kind, next_kind)) {
        change(s, [next_kind](Fields& f) { change_kind(f, static_cast<LightKind>(next_kind)); }, "Change light kind");
    }
    if (some_spot) {
        number_row(s, kit::label("Cone"), &Fields::cone_outer_deg, {.min = 1, .max = 178, .unit = "\xC2\xB0", .decimals = 1}, is_spot, "ux2.light.cone", "Change light cone",
                   [](Fields& f) { f.cone_inner_deg = std::min(f.cone_inner_deg, f.cone_outer_deg); });
    }

    // A lamp and the sun keep their shadows in different flags; other sunlight never has any.
    if (some_reach) switch_row(s, kit::label("Shadows"), &Fields::baked_shadow, has_reach, "ux2.light.shadow", "Change light shadows");
    else if (std::ranges::any_of(all, &Fields::sun)) switch_row(s, kit::label("Shadows"), &Fields::live_shadow, is_sun, "ux2.light.shadow", "Change light shadows");
    if (some_spot) switch_row(s, kit::label("Shadows of moving things"), &Fields::live_shadow, is_spot, "ux2.light.live_shadow", "Change light shadows");
    group_row(s, kit::label("Lights still objects"), group_bits(0), "ux2.light.still");
    group_row(s, kit::label("Lights moving objects"), group_bits(2), "ux2.light.moving");
    kit::EndDisabled();
}

void draw_details_light_advanced(Shell& s, const DetailsTarget& target) {
    settle_live(s, target);
    const std::vector<Fields>& all = view(s, target).fields;
    if (all.empty()) return;
    owner_row(s, target.locked);
    kit::BeginDisabled(target.locked, "why.object.locked");
    use_row(s);
    sun_row(s);
    if (std::ranges::any_of(all, has_reach)) {
        number_row(s, kit::label("Fades out at"), &Fields::fade_range, {.min = 0.05, .max = 1000, .unit = "m"}, has_reach, "ux2.light.fade", "Change light fade");
        constexpr ui::UserText kFalloff[] = {"Soft", "Natural", "Sharp"};
        const std::optional<int> falloff = shared(all, has_reach, [](const Fields& f) { return static_cast<int>(f.atten_exponent) - 1; });
        int now = 0;
        const bool picked = choice_field(kit::label("Gets weaker"), kFalloff, falloff, now);
        item_tooltip("ux2.light.falloff");
        if (picked) change(s, [now](Fields& f) { if (has_reach(f)) f.atten_exponent = static_cast<u32>(now + 1); }, "Change light falloff");
        number_row(s, kit::label("Starts at"), &Fields::offset_start, {.min = 0, .max = 100, .unit = "m"}, has_reach, "ux2.light.starts", "Change where a light starts");
    }
    if (std::ranges::any_of(all, is_spot)) {
        number_row(s, kit::label("Full inside"), &Fields::cone_inner_deg, {.min = 0, .max = 178, .unit = "\xC2\xB0", .decimals = 1}, is_spot, "ux2.light.inner", "Change light cone",
                   [](Fields& f) { f.cone_inner_deg = std::min(f.cone_inner_deg, f.cone_outer_deg); });
        number_row(s, kit::label("Edge falloff"), &Fields::spot_falloff, {.min = 0, .max = 16}, is_spot, "ux2.light.edge", "Change light cone");
    }
    if (std::ranges::any_of(all, has_reach)) switch_row(s, kit::label("Glows in fog"), &Fields::volumetric_fog, has_reach, "ux2.light.fog", "Change light glow in fog");
    switch_row(s, kit::label("Shaft of light"), &Fields::light_shaft, any_light, "ux2.light.shaft", "Change light shaft");
    group_row(s, kit::label("Lights the original sun's group"), group_bits(1), "ux2.light.stock_sun");
    group_row(s, kit::label("Lights everything else"), group_bits(3), "ux2.light.other");
    group_number_row(s);
    kit::EndDisabled();
    script_id_row(s);
}

}  // namespace echo::shell
