#include "media_editors.hpp"
#include "editor_kit.hpp"
#include <ui/inspect_setup.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/handle_math.hpp>
#include <ui/audio_parts.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/names.hpp>
#include <ui/particle_fork.hpp>
#include <ui/particle_parts.hpp>
#include <ui/component_texture_job.hpp>
#include <ui/controller.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/codecs/platform_types.hpp>
#include <imgui.h>
#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include <unordered_set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect::media {
using namespace editor_kit;
namespace {

using VK = registry::ValueKind;

constexpr std::string_view kTextureFields[] = {"colormap", "normalmap", "componentsmap", "emissivemap", "opacitymap"};
constexpr std::string_view kEffectFields[] = {"assetname"};
constexpr std::string_view kTransformFields[] = {"transform", "attachment", "targettransform"};
constexpr std::string_view kSoundEventFields[] = {"soundevent"};

// The level's textures, then the project's own (imported images), so an imported decal image can be picked again.
void texture_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    level_values(scope.document(), scope.names(), kTextureFields, out);
    std::unordered_set<u64> listed;
    for (const SymbolItem& item : out) listed.insert(item.value);
    for (const model::Resource& r : scope.document().resources) {
        const u64 name = static_cast<u64>(r.name);
        if (r.kind != model::ResourceKind::Texture || !listed.insert(name).second) continue;
out.push_back({name, "Project texture " + display_symbol(scope.names(), name), "Imported into this project"});
    }
}
// This level's effects first, then every stock effect of the game.
void effect_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    level_values(scope.document(), scope.names(), kEffectFields, out);
    const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog();
    if (catalog == nullptr || catalog->all().empty()) {
        out.push_back({0, effect_catalog_unavailable() + " Only this level's effects are listed.", {}, true});
        return;
    }
    for (SymbolItem& item : out) {
        if (const importers::StockEffect* effect = catalog->find(item.value)) item.label = effect->label;
    }
    add_stock_effects(*catalog, out);
}
// This level's sounds first, then every event of the game's banks (W4-F15a), stock ambient sounds leading.
void sound_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    level_values(scope.document(), scope.names(), kSoundEventFields, out);
    const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
    if (catalog->empty()) {
        out.push_back({0, sound_events_unavailable() + " Only this level's sounds are listed.", {}, true});
        return;
    }
    static std::shared_ptr<const SoundEventCatalog> listed;
    static std::vector<SymbolItem>                  catalog_items;
    if (listed != catalog) {
        listed = catalog;
        catalog_items.clear();
        std::vector<const SoundEvent*> events;
        catalog->search({}, events);
        for (const SoundEvent* e : events) {
            catalog_items.push_back({e->id, e->label, e->stock_ambient_tables > 0 ? "Stock levels play this as an ambient sound." : "", false});
        }
        if (const u32 numbered = numbered_sound_events(*catalog); numbered > 0) {
            catalog_items.push_back({0, std::to_string(numbered) + " of " + std::to_string(catalog->events().size())
                                            + " sounds have no known name and nothing in the stock levels plays them, so they are listed by bank and number.",
                                     {}, true});
        }
    }
    std::unordered_set<u64> in_level;
    for (const SymbolItem& item : out) in_level.insert(item.value);
    for (const SymbolItem& item : catalog_items) {
        if (!in_level.contains(item.value)) out.push_back(item);
    }
}
void transform_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    level_values(scope.document(), scope.names(), kTransformFields, out);
}

const u64* as_u64(const model::FieldValue& v, u64& scratch) {
    if (const Symbol64* s = std::get_if<Symbol64>(&v.v)) scratch = static_cast<u64>(*s);
    else if (const u64* w = std::get_if<u64>(&v.v)) scratch = *w;
    else if (const u32* u = std::get_if<u32>(&v.v)) scratch = *u;
    else return nullptr;
    return &scratch;
}

f32 stored_float(const EditContext& ctx, std::string_view field) {
    const model::FieldValue* v = ctx.value(field);
    const f32*               f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
    return f != nullptr ? *f : 0.f;
}

FieldSpec transform_spec(std::string_view field, std::string_view label, std::string_view tooltip, bool advanced = false) {
    return FieldSpec{.field = field, .label = label, .tooltip = tooltip, .widget = Widget::Symbol,
                     .source = transform_symbols, .advanced = advanced, .none_all_ones = true};
}

FieldSpec texture_spec(std::string_view field, std::string_view label, std::string_view tooltip, codecs::InputRole role) {
    return FieldSpec{.field = field, .label = label, .tooltip = tooltip, .widget = Widget::ResourceRef,
                     .source = texture_symbols, .group = "Textures", .texture_role = static_cast<u8>(role)};
}

// Leaves drawn by a split row; listed so Advanced greys them as covered.
FieldSpec covered(std::string_view first, std::string_view b, std::string_view c, std::string_view d = {}) {
    return FieldSpec{.field = first, .widget = Widget::Hidden, .channel_fields = {b, c, d}};
}

// ── Sound (CSoundCR) ──

constexpr std::string_view kSoundPosition[] = {"position.x", "position.y", "position.z"};
constexpr std::string_view kSoundOrientation[] = {"orientation.x", "orientation.y", "orientation.z", "orientation.w"};

const FieldSpec kSoundFields[] = {
    {.field = "scale", .label = "Emitter size", .tooltip = "Size of the sound emitter.", .widget = Widget::Float,
     .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "x"},
    transform_spec("transform", "Follows point", "The named point of this object's model the sound follows."),
    {.field = "usetransformoffset", .label = "Offset from the point",
     .tooltip = "Place the emitter relative to the named transform instead of the object.", .widget = Widget::Bool},
    covered("position.x", "position.y", "position.z"),
    covered("orientation.x", "orientation.y", "orientation.z", "orientation.w"),
};
constexpr std::string_view kPad76[] = {"pad76"};
// FA-CR-19 asks for attenuation and occlusion. SSoundCD's record places the emitter and holds no sound settings.
constexpr AbsentField kSoundAbsent[] = {
    {"Attenuation", "Not stored on this component: its record places the emitter (offset, rotation, size, follow "
                    "transform) only. How the sound fades with distance comes with the sound that plays through it.",
     "set by the sound"},
    {"Occlusion", "Not stored on this component: its record places the emitter (offset, rotation, size, follow "
                  "transform) only. Whether walls muffle the sound comes with the sound that plays through it.",
     "set by the sound"},
};

// ── Ambient sound (CAmbientSoundCR) ──

const FieldSpec kAmbientFields[] = {
    {.field = "soundevent", .label = "Sound", .tooltip = "Looping sound event this ambient emitter plays.",
     .widget = Widget::SoundSymbol, .source = sound_symbols},
    {.field = "loddistance", .label = "Audible distance", .tooltip = "Beyond this distance the sound stops playing.",
     .widget = Widget::Float, .min = 0.f, .max = 1000.f, .speed = 0.1f, .unit = "m"},
    {.field = "rtpcname", .label = "Parameter", .tooltip = "Sound-engine parameter the emitter drives along its path.",
     .widget = Widget::Int, .advanced = true},
};
constexpr std::string_view kAmbientHidden[] = {"pad114", "spline.degree", "spline.form"};
// FA-CR-28 asks for volume, pitch and randomisation. SAmbientSoundCD's record holds the sound, the audible distance,
// the path and one sound-engine parameter.
constexpr AbsentField kAmbientAbsent[] = {
    {"Volume", "Not stored on this component: its record holds the sound, the audible distance, the path and one "
               "sound-engine parameter only. The sound event carries its own volume.",
     "set by the sound event"},
    {"Pitch", "Not stored on this component: its record holds the sound, the audible distance, the path and one "
              "sound-engine parameter only. The sound event carries its own pitch.",
     "set by the sound event"},
    {"Randomisation", "Not stored on this component: its record holds the sound, the audible distance, the path and one "
                      "sound-engine parameter only. The sound event carries its own variation.",
     "set by the sound event"},
};

// ── Particle effect (CParticleEffectCR) ──

const FieldSpec kParticleFields[] = {
    {.field = "assetname", .label = "Effect", .tooltip = "Particle effect to play.", .widget = Widget::ResourceRef,
     .source = effect_symbols},
    transform_spec("attachment", "Attach to", "Named transform the effect is attached to."),
    {.field = "offset", .label = "Offset", .tooltip = "Position of the effect relative to its attach point.",
     .widget = Widget::Vec3, .min = -100.f, .max = 100.f, .speed = 0.005f, .unit = "m"},
    {.field = "rot", .label = "Rotation", .tooltip = "Rotation of the effect relative to its attach point.",
     .widget = Widget::Vec3, .min = -360.f, .max = 360.f, .speed = 0.5f, .unit = "deg"},
    {.field = "scale", .label = "Scale", .tooltip = "Size of the effect on each axis.", .widget = Widget::Vec3,
     .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "x"},
    {.field = "ignoreattachrot", .label = "Ignore attach rotation",
     .tooltip = "Keep the effect's own orientation instead of turning with its attach point.", .widget = Widget::Bool},
    {.field = "updateondisable", .label = "Keep updating when disabled",
     .tooltip = "The effect keeps simulating while its component is disabled.", .widget = Widget::Bool, .advanced = true},
    {.field = "attachtype", .label = "Attach type", .tooltip = "Engine attach mode (raw value).", .widget = Widget::Int,
     .advanced = true},
};

// ── Billboard (CBillboardCR) ──

constexpr std::string_view kBillboardUp[] = {"up.x", "up.y", "up.z"};

const FieldSpec kBillboardFields[] = {
    transform_spec("transform", "Attach point", "Named transform the sprite sits on."),
    transform_spec("targettransform", "Faces point", "The named point the picture turns to face."),
    covered("up.x", "up.y", "up.z"),
};

// ── Decal (CDecalCR) ──

const FieldSpec kDecalFields[] = {
    texture_spec("colormap", "Colour", "Colour texture of the decal.", codecs::InputRole::Albedo),
    texture_spec("normalmap", "Normal", "Normal (bump) texture of the decal.", codecs::InputRole::Normal),
    texture_spec("componentsmap", "Components", "Roughness / metal texture of the decal.", codecs::InputRole::Surface),
    texture_spec("emissivemap", "Glow", "Glow (emissive) texture of the decal.", codecs::InputRole::Emissive),
    texture_spec("opacitymap", "Opacity", "Texture that masks where the decal shows.", codecs::InputRole::Opacity),
    {.field = "emissivetint.r", .label = "Glow colour", .tooltip = "Colour multiplied into the glow texture.",
     .widget = Widget::ColourRgb, .channel_fields = {"emissivetint.g", "emissivetint.b"}, .group = "Look"},
    {.field = "emissiveintensity", .label = "Glow strength", .tooltip = "How bright the glow is.",
     .widget = Widget::Float, .min = 0.f, .max = 50.f, .speed = 0.05f, .unit = "x", .group = "Look"},
    {.field = "opacity", .label = "Opacity", .tooltip = "How strongly the decal blends over the surface.",
     .widget = Widget::Slider, .min = 0.f, .max = 1.f, .group = "Look"},
    {.field = "diffuseopacity", .label = "Colour opacity", .tooltip = "How strongly the decal's colour blends.",
     .widget = Widget::Slider, .min = 0.f, .max = 1.f, .group = "Look"},
    {.field = "normalopacity", .label = "Normal opacity", .tooltip = "How strongly the decal's bumps blend.",
     .widget = Widget::Slider, .min = 0.f, .max = 1.f, .group = "Look"},
    {.field = "specularopacity", .label = "Shine opacity", .tooltip = "How strongly the decal's shine blends.",
     .widget = Widget::Slider, .min = 0.f, .max = 1.f, .group = "Look"},
    {.field = "decalscale", .label = "Size", .tooltip = "Scale of the projected decal.", .widget = Widget::Float,
     .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "x", .group = "Placement"},
    {.field = "rotation", .label = "Rotation", .tooltip = "Spin of the decal around its projection axis.",
     .widget = Widget::Float, .speed = 0.01f, .unit = "rad", .group = "Placement"},
    {.field = "sortpriority", .label = "Draw order", .tooltip = "Order among overlapping decals.",
     .widget = Widget::Int, .group = "Placement"},
    transform_spec("transform", "Attach point", "Named transform the decal follows.", true),
    {.field = "fadedist", .label = "Fade distance", .tooltip = "Distance setting for fading the decal out (engine fadedist).",
     .widget = Widget::Float, .min = 0.f, .max = 1000.f, .speed = 0.1f, .unit = "m", .advanced = true},
    {.field = "fadeoutdist", .label = "Fade out distance",
     .tooltip = "Distance setting for fading the decal out (engine fadeoutdist).", .widget = Widget::Float, .min = 0.f,
     .max = 1000.f, .speed = 0.1f, .unit = "m", .advanced = true},
    {.field = "uvscale.u", .label = "Tiling U", .tooltip = "Texture repeats across the decal.", .widget = Widget::Float,
     .speed = 0.01f, .unit = "x", .advanced = true},
    {.field = "uvscale.v", .label = "Tiling V", .tooltip = "Texture repeats down the decal.", .widget = Widget::Float,
     .speed = 0.01f, .unit = "x", .advanced = true},
    {.field = "uvoffset.u", .label = "Offset U", .tooltip = "Texture shift across the decal.", .widget = Widget::Float,
     .speed = 0.01f, .unit = "uv", .advanced = true},
    {.field = "uvoffset.v", .label = "Offset V", .tooltip = "Texture shift down the decal.", .widget = Widget::Float,
     .speed = 0.01f, .unit = "uv", .advanced = true},
};

const SplitRow kSplitRows[] = {
    {"CSoundCR", kSoundPosition,
     {.field = "position", .label = "Emitter offset", .tooltip = "Where the emitter sits relative to the object.",
      .widget = Widget::Position, .min = -100.f, .max = 100.f, .speed = 0.01f, .unit = "m"}},
    {"CSoundCR", kSoundOrientation,
     {.field = "orientation", .label = "Emitter rotation", .tooltip = "Which way the emitter faces.",
      .widget = Widget::Rotation, .unit = "deg"}},
    {"CBillboardCR", kBillboardUp,
     {.field = "up", .label = "Up direction", .tooltip = "Which way is up for the sprite.", .widget = Widget::Direction}},
};

void split_row(EditContext& ctx, const SplitRow& row) {
    model::FieldValue shown;
    if (row.leaves.size() == 4) {
        Quat q{};
        q.x = stored_float(ctx, row.leaves[0]);
        q.y = stored_float(ctx, row.leaves[1]);
        q.z = stored_float(ctx, row.leaves[2]);
        q.w = stored_float(ctx, row.leaves[3]);
        shown = model::FieldValue{VK::Quat, q};
    } else {
        shown = model::FieldValue{VK::Vec3, Vec3{stored_float(ctx, row.leaves[0]), stored_float(ctx, row.leaves[1]),
                                                 stored_float(ctx, row.leaves[2])}};
    }
    if (!ctx.value_widget(row.spec, shown)) return;
    if (const Quat* q = std::get_if<Quat>(&shown.v)) {
        const f32 parts[] = {q->x, q->y, q->z, q->w};
        write_split(ctx, row.leaves, parts, row.spec.label);
    } else if (const Vec3* v = std::get_if<Vec3>(&shown.v)) {
        const f32 parts[] = {v->x, v->y, v->z};
        write_split(ctx, row.leaves, parts, row.spec.label);
    }
}

void draw_split_rows(EditContext& ctx, std::string_view type) {
    for (const SplitRow& row : kSplitRows) {
        if (row.type_name == type) split_row(ctx, row);
    }
}

void draw_sound(EditContext& ctx) {
    draw_split_rows(ctx, "CSoundCR");
    ::echo::shell::kit::TextDisabled("This component places the emitter; it stores no sound id.");
    draw_absent_fields(kSoundAbsent);
}

void draw_ambient(EditContext&) { draw_absent_fields(kAmbientAbsent); }

constexpr u32 kAudibleDistanceHandle = 1;
constexpr f32 kAudibleDistanceStep = 0.1f;   // the card's drag speed

// HandleText keeps a view of its text until drawn, so each caller passes a string that outlives the frame.
void show_audible_distance(std::string& slot, const Vec3& knob, f32 metres, u32 colour) {
    char text[64];
    std::snprintf(text, sizeof text, "Audible distance %.1f m", metres);
    slot = text;
    add_handle_text({knob, colour, slot});
}

// A knob on the audible-distance ring the viewport draws (design 3.11 item 2): a drag previews the new ring and
// only the release writes, one undo step, through the same row the card and ambient_sound.set write. Not h.sphere:
// its centre knob would drag nothing here, because the ring is centred on the actor and moves with it.
void ambient_handles(HandleContext& h) {
    const std::optional<AmbientSoundFields> stored = ambient_sound_fields(h.component());
    if (!stored) return;
    const f32  shown = std::isfinite(stored->audible_distance) && stored->audible_distance > 0.f ? stored->audible_distance : 0.f;
    const Vec3 centre = h.actor().transform.pos;
    Vec3       knob{centre.x + shown, centre.y, centre.z};

    // One knob is hovered and one dragged at a time, so a slot each is enough.
    static std::string hover_label, drag_label;
    const u32 colour = audio_range_colour(AudioKind::AmbientSound);
    const HandleState state = h.point(kAudibleDistanceHandle, knob, HandleStyle{.colour_rgba = colour});
    if (state == HandleState::Hover) {
        show_audible_distance(hover_label, knob, shown, colour);
        return;
    }
    if (state != HandleState::Dragging && state != HandleState::Released) return;

    const Vec3 arm{knob.x - centre.x, knob.y - centre.y, knob.z - centre.z};
    const f32  dragged = std::max(kAudibleDistanceStep, snap(std::sqrt(arm.x * arm.x + arm.y * arm.y + arm.z * arm.z), kAudibleDistanceStep));
    if (state == HandleState::Dragging) {
        constexpr int kSegments = 48;
        static std::vector<HandleLine> ring;
        ring.clear();
        for (const ::echo::ui::inspect::RingPlane& plane : ::echo::ui::inspect::kAudioRingPlanes) {
            for (int i = 0; i < kSegments; ++i) {
                ring.push_back({::echo::ui::inspect::ring_point(centre, {}, dragged, plane, i, kSegments),
                                ::echo::ui::inspect::ring_point(centre, {}, dragged, plane, i + 1, kSegments), colour, false});
            }
        }
        add_handle_lines(ring);
        show_audible_distance(drag_label, knob, dragged, colour);
        if (!audible_handle_writes_per_move_for_test()) return;
    }
    if (dragged == shown) return;
    if (std::optional<model::ComponentInstance> next = with_ambient_sound_fields(h.component(), {stored->event, dragged})) {
        (void)h.edit().replace(std::move(*next), "Change audible distance");
    }
}

void draw_billboard(EditContext& ctx) { draw_split_rows(ctx, "CBillboardCR"); }

// ── Particle effect: Look and On/off groups (PARTICLES P3) ──

namespace particle = model::particle;

u32 components_of(particle::ParamType type) { return type == particle::ParamType::Unknown ? 0 : static_cast<u32>(type) + 1; }

std::optional<u64> asset_value(const EditContext& ctx) {
    const model::FieldValue* v = ctx.value("assetname");
    if (v == nullptr) return std::nullopt;
    u64 scratch = 0;
    const u64* asset = as_u64(*v, scratch);
    return asset ? std::optional<u64>(*asset) : std::nullopt;
}

Status refused_status(std::string code, std::string message) {
    return Status({Diagnostic{.severity = Severity::Blocking, .code = std::move(code), .message = std::move(message)}});
}

FieldSpec look_spec(const LookRow& row, std::string_view id) {
    FieldSpec spec{.field = id, .label = row.label, .speed = 0.01f};
    spec.tooltip = row.overridden ? "This object's own value for the effect's input." : "Uses the effect's own value.";
    spec.override_state = row.overridden ? 2 : 1;
    const u32 n = components_of(row.value.type);
    if (row.colour && n >= 3) spec.widget = Widget::ColourRgb;
    else spec.widget = n == 1 ? Widget::Float : n == 2 ? Widget::Vec2 : n == 3 ? Widget::Vec3 : Widget::Vec4;
    return spec;
}

model::FieldValue look_value(const LookRow& row, const FieldSpec& spec) {
    const std::array<f32, 4>& v = row.value.v;
    if (spec.widget == Widget::Float) return {VK::F32, v[0]};
    if (spec.widget == Widget::Vec4) return {VK::Quat, Quat{v[0], v[1], v[2], v[3]}};
    return {VK::Vec3, Vec3{v[0], v[1], v[2]}};
}

void store_value(const model::FieldValue& shown, particle::EffectParam& p) {
    if (const f32* f = std::get_if<f32>(&shown.v)) p.v[0] = *f;
    else if (const Vec3* x = std::get_if<Vec3>(&shown.v)) {
        p.v[0] = x->x;
        p.v[1] = x->y;
        p.v[2] = x->z;
    }
    else if (const Quat* q = std::get_if<Quat>(&shown.v)) p.v = {q->x, q->y, q->z, q->w};
}

// The Look rows of the card drawn last, read again only after a published change or for another component.
struct LookCache {
    u64                           revision = ~u64{0};
    const model::Document*        document = nullptr;
    const void*                   component = nullptr;
    const importers::StockEffect* effect = nullptr;
    bool                          readable = false;
    std::vector<LookRow>          rows;
};
LookCache g_look_cache;

void draw_look(EditContext& ctx, const importers::StockEffect* effect) {
    LookCache& cache = g_look_cache;
    const u64  revision = ctx.controller().edit_revision();
    if (cache.revision != revision || cache.document != &ctx.document() || cache.component != &ctx.component() || cache.effect != effect) {
        const Result<std::vector<particle::EffectParam>> stored = particle::read_params(ctx.component());
        cache = {revision, &ctx.document(), &ctx.component(), effect, stored.has_value(), {}};
        if (stored.has_value()) cache.rows = look_rows(effect, stored.value());
    }
    if (!cache.readable) {
        ::echo::shell::kit::TextDisabled("The effect's inputs could not be read.");
        return;
    }
    const std::vector<LookRow>& rows = cache.rows;
    if (effect == nullptr) {
        const std::string why = effect_catalog_unavailable();
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", why.empty() ? "This effect is not one of the game's; only its stored inputs are shown."
                                             : (why + " Only the stored inputs are shown.").c_str()));
    } else if (std::ranges::none_of(rows, &LookRow::colour)) {
        ::echo::shell::kit::TextWrapped("This effect's colour is part of the effect itself. Use 'Edit this effect's look' to change it.");
    }
    if (rows.empty()) kit::EmptyState(nullptr, nullptr, "This effect stores no inputs to edit.");
    for (const LookRow& row : rows) {
        if (row.value.type == particle::ParamType::Unknown) {
            ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s: stored with a type the editor does not know; kept as is.", row.label.c_str()));
            continue;
        }
        // Keyed by the input's hash, so two inputs with one shown name keep apart; the tooltip shows the name.
        const u64 input = static_cast<u64>(row.value.name);
        ImGui::PushID(reinterpret_cast<const char*>(&input), reinterpret_cast<const char*>(&input + 1));
        const std::string field = "effectparams." + foundation::id_name(input, foundation::IdKind::Field);
        const FieldSpec   spec = look_spec(row, field);
        model::FieldValue shown = look_value(row, spec);
        if (ctx.value_widget(spec, shown)) {
            particle::EffectParam next = row.value;
            store_value(shown, next);
            (void)write_param(ctx, effect, next, row.label);
        }
        if (row.overridden) {
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
            if (kit::Button("Reset to effect default", kit::Kind::Secondary, kit::Size::Sm)) (void)reset_param(ctx, row.value.name, row.label);
            ::echo::shell::kit::EndDisabled();
        }
        ImGui::PopID();
    }
}

void draw_on_off(EditContext& ctx) {
    constexpr u32 kDisableOnInit = 0x01;   // component_flags: DisableComponentOnInit
    const model::FieldValue* flags = ctx.value("component_flags");
    const u32* bits = flags != nullptr ? std::get_if<u32>(&flags->v) : nullptr;
    if (bits == nullptr) ::echo::shell::kit::TextDisabled("Starts on: not stored for this object.");
    else ::echo::shell::kit::Text(::echo::shell::kit::format("Starts on: %s", (*bits & kDisableOnInit) != 0 ? "no, a script switches it on" : "yes"));
}

// PARTICLES Â§3.7 (A1): make an editable copy of the effect (or reuse the copy the emitter already plays) and open the
// Effect panel on it. "all its placements" points every emitter playing the effect at the copy; "this one only" just
// this emitter. Each is one History step (ui::fork_effect, as the agent's effect.fork).
void edit_look_buttons(EditContext& ctx) {
    const model::Document& doc = ctx.document();
    const std::optional<u64> played = ui::played_effect(ctx.component());
    if (!played) return;
    const ui::EmitterRef self{ctx.actor().id, static_cast<u32>(ctx.component_index())};
    const bool fork = ui::effect_fork(doc, *played) != nullptr;
    static std::string refusal;
    const auto run = [&](std::span<const ui::EmitterRef> rows, bool reuse) {
        if (reuse) {
            ui::open_effect_editor(*played);
            return;
        }
        Result<u64> made = ui::fork_effect(ctx.controller(), *played, rows);
        if (made.has_value()) ui::open_effect_editor(made.value());
        refusal = made.has_value() || made.diagnostics().empty() ? std::string() : made.diagnostics().front().message;
    };
    ::echo::shell::kit::BeginDisabled(ctx.locked(), "why.object.locked");
    if (fork && ui::inspect::shared_fields()) {   // Details shows the copy's settings right below
        if (ui::emitters_playing(doc, *played).size() > 1 && kit::Button("Give this one a look of its own")) run(std::span(&self, 1), false);
    } else {
        // The emitters playing the effect are listed only on a click: the card draws every frame.
        if (kit::Button("Edit this effect's look (all its placements)")) run(ui::emitters_playing(doc, *played), fork);
        if (!ui::inspect::shared_fields()) ImGui::SameLine();
        if (kit::Button("Edit this effect's look (this one only)"))
            run(std::span(&self, 1), fork && ui::emitters_playing(doc, *played).size() == 1);
    }
    ::echo::shell::kit::EndDisabled();
    if (!refusal.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", refusal.c_str()));
}

// Buttons of later packets (the script switch, editing the effect's look) are drawn here, each in its own block.
void particle_card_actions(EditContext& ctx) {
    edit_look_buttons(ctx);
}

void draw_particle(EditContext& ctx) {
    const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog();
    const std::optional<u64> asset = asset_value(ctx);
    const importers::StockEffect* effect = catalog != nullptr && asset ? catalog->find(*asset) : nullptr;
    ImGui::SetNextItemOpen(false, ImGuiCond_Once);
    if (::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label("Look##particle"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
        draw_look(ctx, effect);
        ImGui::TreePop();
    }
    ImGui::SetNextItemOpen(false, ImGuiCond_Once);
    if (::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label("On/off##particle"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
        draw_on_off(ctx);
        ImGui::TreePop();
    }
    particle_card_actions(ctx);
}

// ── Decal: your own image into a texture slot ──

std::filesystem::path pick_image_file() {
    wchar_t       buffer[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"Images (*.png, *.jpg, *.tga, *.bmp)\0*.png;*.jpg;*.jpeg;*.tga;*.bmp\0All files\0*.*\0";
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    return GetOpenFileNameW(&ofn) ? std::filesystem::path(buffer) : std::filesystem::path{};
}

// The card's one import at a time, and the line it leaves on the card it was started from.
struct DecalImport {
    std::optional<ComponentTextureJob> job;
    ActorId                            actor{};
    int                                component_index = -1;
    std::string                        slot;   // the slot's label, for the note
    std::string                        note;
};
DecalImport g_decal_import;

// Every texture slot with an import role takes a file; the import is component.import_texture's, run as a job.
void draw_decal(EditContext& ctx) {
    DecalImport& imp = g_decal_import;
    tick_texture_import(ctx.controller());
    kit::SubHeading("Your own image");
    ::echo::shell::kit::BeginDisabled(ctx.locked() || imp.job.has_value(), "why.decal.busy");
    for (const FieldSpec& spec : kDecalFields) {
        const auto role = static_cast<codecs::InputRole>(spec.texture_role);
        if (spec.texture_role == 0 || importers::target_texture_format(codecs::Platform::Win10, role, 0) == 0) continue;
        const std::optional<FieldId> id = field_id(ctx.component().system, spec.field);
        if (!id) continue;
        ImGui::PushID(spec.field.data(), spec.field.data() + spec.field.size());
        ImGui::AlignTextToFramePadding();
        ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(spec.label.data(), spec.label.data() + spec.label.size()));
        ImGui::SameLine();
        const bool clicked = kit::Button("Import image...");
        ImGui::PopID();
        if (!clicked) continue;
        const std::filesystem::path file = pick_image_file();
        if (file.empty()) continue;
        imp.job.emplace(ctx.controller(), ctx.actor().id, ctx.component_index(), *id, role, file);
        imp.actor           = ctx.actor().id;
        imp.component_index = ctx.component_index();
        imp.slot            = std::string(spec.label);
        imp.note.clear();
    }
    ::echo::shell::kit::EndDisabled();
    if (imp.actor != ctx.actor().id || imp.component_index != ctx.component_index()) return;
    if (imp.job) ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Importing %s into %s...", imp.job->file_name().c_str(), imp.slot.c_str()));
    else if (!imp.note.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", imp.note.c_str()));
}

// FA-CR-27: the overridden slots by name. The record holds no slots; each canvas on the actor names the texture its
// screen replaces, and registers with the actor's first Texture override (canvas_rows.cpp).
void draw_texture_override(EditContext& ctx) {
    ::echo::shell::kit::TextWrapped("Turns on this model's texture overrides. The component stores no settings of its own: each screen "
                       "on this object names the texture its screen replaces.");
    const auto& components = ctx.actor().components;
    const auto first = std::ranges::find(components, ctx.component().system, &model::ComponentInstance::system);
    if (first != components.end() && first - components.begin() != ctx.component_index()) {
        ::echo::shell::kit::TextDisabled("Screens use this object's first Texture override; this one adds nothing.");
        return;
    }
    // Rebuilt only when the document changes, never per frame.
    static struct {
        u64 generation = ~0ull, revision = ~0ull;
        std::vector<CanvasRow> rows;
    } cache;
    const EditorController& controller = ctx.controller();
    if (cache.generation != controller.document_generation() || cache.revision != controller.edit_revision()) {
        cache.rows = canvas_rows(ctx.document()).rows;
        cache.generation = controller.document_generation();
        cache.revision = controller.edit_revision();
    }
    kit::SubHeading("Overridden textures");
    int listed = 0;
    for (const CanvasRow& row : cache.rows) {
        if (row.receiver != ctx.actor().id || row.duplicate_of != CanvasRow::kNone) continue;
        const std::string texture = row.texture == 0 ? std::string("(no texture named)") : display_symbol(ctx.names(), row.texture);
        const std::string canvas = row.canvas == 0 ? std::string("a screen with no screen set") : display_symbol(ctx.names(), row.canvas);
        ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s: replaced by %s", texture.c_str(), canvas.c_str()));
        ++listed;
    }
    if (listed == 0) kit::EmptyState(nullptr, nullptr, "No screen on this object replaces a texture, so nothing is overridden yet.");
}

}  // namespace

void tick_texture_import(EditorController& c) {
    DecalImport& imp = g_decal_import;
    if (!imp.job) return;
    using Step = ComponentTextureJob::Step;
    const Step step = imp.job->poll(c);
    if (step == Step::Encoding) return;
    const std::string& file = imp.job->file_name();
    const std::span<const Diagnostic> why = imp.job->status().diagnostics();
    if (step == Step::Applied) imp.note = "Imported " + file + " into " + imp.slot + ".";
    else if (step == Step::Stale) imp.note = "The import of " + file + " was dropped: the level or this decal changed while it ran.";
    else imp.note = why.empty() ? "The import of " + file + " failed." : why.front().message;
    imp.job.reset();
}

namespace {

const ComponentEditor kEditors[] = {
    {.type_name = "CSoundCR", .title = "Sound emitter", .fields = kSoundFields, .hidden = kPad76, .draw = draw_sound,
     .order = 50},
    {.type_name = "CAmbientSoundCR", .title = "Ambient sound", .fields = kAmbientFields, .hidden = kAmbientHidden,
     .draw = draw_ambient, .handles = ambient_handles, .order = 51},
    {.type_name = "CParticleEffectCR", .title = "Particle effect", .fields = kParticleFields, .draw = draw_particle,
     .order = 52},
    {.type_name = "CBillboardCR", .title = "Billboard", .fields = kBillboardFields, .hidden = kPad76,
     .draw = draw_billboard, .order = 53},
    {.type_name = "CDecalCR", .title = "Decal", .fields = kDecalFields, .draw = draw_decal, .order = 54},
    {.type_name = "CTextureOverrideCR", .title = "Texture override", .draw = draw_texture_override, .order = 55},
};

const ComponentEditorRegistration kRegistrations[] = {
    ComponentEditorRegistration{kEditors[0]}, ComponentEditorRegistration{kEditors[1]},
    ComponentEditorRegistration{kEditors[2]}, ComponentEditorRegistration{kEditors[3]},
    ComponentEditorRegistration{kEditors[4]}, ComponentEditorRegistration{kEditors[5]},
};

}  // namespace

bool write_split(EditContext& ctx, std::span<const std::string_view> leaves, std::span<const f32> values,
                 std::string_view label) {
    const CsNameHash system = ctx.component().system;
    for (std::size_t i = 0; i < leaves.size() && i < values.size(); ++i) {
        const std::optional<FieldId> id = field_id(system, leaves[i]);
        if (!id) {
            ctx.cancel();
            return false;
        }
        ctx.stage(*id, model::FieldValue{VK::F32, values[i]});
    }
    return ctx.commit(label).ok();
}

std::span<const SplitRow> split_rows() { return kSplitRows; }

void level_values(const model::Document& doc, const NameTable& names, std::span<const std::string_view> fields,
                  std::vector<SymbolItem>& out) {
    out.clear();
    struct SystemFields { CsNameHash system; std::vector<FieldId> ids; };
    std::vector<SystemFields> resolved;   // a level holds a few dozen systems
    std::unordered_map<u64, u32> uses;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            auto it = std::find_if(resolved.begin(), resolved.end(),
                                   [&](const SystemFields& s) { return s.system == comp.system; });
            if (it == resolved.end()) {
                SystemFields entry{comp.system, {}};
                for (std::string_view f : fields) {
                    if (const std::optional<FieldId> id = field_id(comp.system, f)) entry.ids.push_back(*id);
                }
                it = resolved.insert(resolved.end(), std::move(entry));
            }
            if (it->ids.empty()) continue;
            for (const auto& [fid, value] : comp.fields) {
                if (std::find(it->ids.begin(), it->ids.end(), fid) == it->ids.end()) continue;
                u64 scratch = 0;
                const u64* v = as_u64(value, scratch);
                if (v != nullptr && *v != 0 && *v != ~0ull) ++uses[*v];
            }
        }
    }
    out.reserve(uses.size());
    for (const auto& [value, count] : uses) {
out.push_back({value, display_symbol(names, value),
                       "Used " + std::to_string(count) + (count == 1 ? " time" : " times") + " in this level"});
    }
    std::sort(out.begin(), out.end(), [&](const SymbolItem& a, const SymbolItem& b) {
        const u32 ua = uses[a.value], ub = uses[b.value];
        return ua != ub ? ua > ub : a.label < b.label;
    });
}

std::span<const std::string_view> texture_fields() { return kTextureFields; }
std::span<const std::string_view> effect_fields() { return kEffectFields; }
std::span<const std::string_view> transform_fields() { return kTransformFields; }

std::vector<LookRow> look_rows(const importers::StockEffect* effect, std::span<const particle::EffectParam> stored) {
    std::vector<LookRow> rows;
    const auto stored_of = [&](Symbol64 name) { return std::ranges::find(stored, name, &particle::EffectParam::name); };
    const auto listed = [&](Symbol64 name) { return std::ranges::find(rows, name, [](const LookRow& r) { return r.value.name; }) != rows.end(); };
    if (effect != nullptr) {
        for (const importers::EffectParamName& input : effect->params) {
            if (listed(input.name)) continue;
            LookRow row{.label = input.label, .colour = input.colour};
            if (const auto own = stored_of(input.name); own != stored.end()) {
                row.value = *own;
                row.overridden = true;
            } else if (const auto def = std::ranges::find(effect->defaults, input.name, &particle::EffectParam::name);
                       def != effect->defaults.end()) {
                row.value = *def;
            } else {
                row.value = particle::EffectParam{.name = input.name, .type = input.type, .raw_type = static_cast<u32>(input.type)};
            }
            rows.push_back(std::move(row));
        }
    }
    for (const particle::EffectParam& own : stored) {
        if (listed(own.name)) continue;   // duplicate names: edits address the first
        rows.push_back({.value = own, .label = "param " + kit::IdName(static_cast<u64>(own.name)), .overridden = true});
    }
    return rows;
}

Status write_param(EditContext& ctx, const importers::StockEffect* effect, const particle::EffectParam& param,
                   std::string_view label) {
    const Result<std::vector<particle::EffectParam>> stored = particle::read_params(ctx.component());
    if (!stored.has_value()) return Status(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    const bool overridden = std::ranges::find(stored.value(), param.name, &particle::EffectParam::name) != stored.value().end();
    const bool takes = effect != nullptr
                       && std::ranges::find(effect->params, param.name, &importers::EffectParamName::name) != effect->params.end();
    if (!overridden && !takes && !g_mutant_param_skip_input_check) {
        return refused_status("PARTICLE.NO_INPUT", "the effect has no input " + kit::IdName(static_cast<u64>(param.name))
                                                       + " to set; only the inputs it takes can be overridden");
    }
    if (g_mutant_param_commit_per_channel) {
        const auto own = std::ranges::find(stored.value(), param.name, &particle::EffectParam::name);
        particle::EffectParam partial = param;
        if (own != stored.value().end()) partial.v = own->v;
        for (u32 i = 0; i < components_of(param.type); ++i) {
            partial.v[i] = param.v[i];
            Result<model::ComponentInstance> next = particle::set_param(ctx.component(), partial);
            if (!next.has_value()) return Status(std::vector<Diagnostic>(next.diagnostics().begin(), next.diagnostics().end()));
            if (Status s = ctx.replace(std::move(next.value()), label); !s.ok()) return s;
        }
        return {};
    }
    Result<model::ComponentInstance> next = particle::set_param(ctx.component(), param);
    if (!next.has_value()) return Status(std::vector<Diagnostic>(next.diagnostics().begin(), next.diagnostics().end()));
    return ctx.replace(std::move(next.value()), label);
}

Status reset_param(EditContext& ctx, Symbol64 name, std::string_view label) {
    const Result<std::vector<particle::EffectParam>> stored = particle::read_params(ctx.component());
    if (!stored.has_value()) return Status(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    if (std::ranges::find(stored.value(), name, &particle::EffectParam::name) == stored.value().end()) return {};
    Result<model::ComponentInstance> next = particle::erase_param(ctx.component(), name);
    if (!next.has_value()) return Status(std::vector<Diagnostic>(next.diagnostics().begin(), next.diagnostics().end()));
    return ctx.replace(std::move(next.value()), label);
}

void add_stock_effects(const importers::EffectCatalog& catalog, std::vector<SymbolItem>& out) {
    std::unordered_set<u64> listed;
    for (const SymbolItem& item : out) listed.insert(item.value);
    for (const importers::StockEffect& effect : catalog.all()) {
        if (listed.contains(effect.name)) continue;
        std::string where = effect.levels.empty() ? std::string("no stock level")
                          : effect.levels.size() == 1 ? effect.levels.front()
                          : effect.levels.front() + " and " + std::to_string(effect.levels.size() - 1) + " other levels";
        out.push_back({effect.name, effect.label,
                       "placed " + std::to_string(effect.placed) + (effect.placed == 1 ? " time in " : " times in ") + where});
    }
}

}  // namespace echo::ui::inspect::media

namespace echo::ui::inspect {
}  // namespace echo::ui::inspect
