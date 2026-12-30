// UI_GIZMOS §5.1-§5.2, §5.7, §7: marker actors, Document lights and ownerless shape groups as gizmo items.
#include <ui/gizmo_model.hpp>
#include <ui/finding_text.hpp>
#include <ui/canvas_rows.hpp>

#include <ui/gizmo_style.hpp>
#include <ui/handle_math.hpp>
#include <ui/light_gizmos.hpp>
#include <ui/light_views.hpp>
#include <ui/lod_zone.hpp>
#include <ui/object_names.hpp>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/persistence/minted_name.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace echo::ui {

namespace {

using K = GizmoKind;
namespace gp = model::gameplay;

constexpr u32 kNone = GizmoItem::kNone;
constexpr u16 kNoRow = 0xFFFF;
constexpr u16 kOwnerPlacedPriority = 0x8000;
// Spawn facing (§6 [I]): the actor's local axis a spawned player looks along, pinned by gizmo_model_tests (4).
constexpr Vec3 kFacingAxis{0.f, 0.f, 1.f};
// Every model component keeps its asset symbol at field 21 (views.cpp's rule for what an actor draws).
constexpr FieldId kModelAssetField{21};

constexpr GizmoKindStem kStems[] = {
    {"CR15SpawnPoint", K::SpawnPoint, false},
    {"CR15FlagBase", K::Goal, false},
    {"CR15Frisbee", K::Disc, false},
    {"CR15SyncGrab", K::GrabPoint, false},
    {"CR15Team", K::TeamObject, false},
    {"CTeam", K::TeamObject, false},
    {"CPlatform", K::Platform, false},
    {"CR15Platform", K::Platform, false},
    {"CR15KillVol", K::KillVolume, false},
    {"CR15NetCaptureVolume", K::CaptureVolume, false},
    {"CR15NetRemoteVolumeQuery", K::VolumeQuery, false},
    {"CCheckpoint", K::Checkpoint, false},
    {"CComponentLODZone", K::LodZone, false},   // F2: ahead of the script stems; a zone actor often carries a script
    {"CR15NetSpectatorCamera", K::SpectatorCamera, false},
    {"CCanvasUI", K::Canvas, false},
    {"CSharedCanvasUI", K::SharedCanvas, false},
    {"CR15UIPage", K::UiPage, true},
    {"CR15VRMenuWidget", K::UiPage, false},
    {"CR15UILayout", K::UiPage, false},
    {"CR15ButtonInteract", K::Button, false},
    {"CR15TouchInteract", K::Button, false},
    {"CR15NetTouchInteract", K::Button, false},
    {"CBillboard", K::Billboard, false},
    {"CR15DockToView", K::Billboard, false},
    {"CParticleEffect", K::Effect, false},
    {"CDecal", K::Decal, false},
    {"CSound", K::Sound, false},
    {"CAmbientSound", K::AmbientSound, false},
    {"CScript", K::Script, false},
    {"CEvent", K::Event, false},
    {"CList", K::List, false},
    {"CR15Trigger", K::Input, false},
    {"CInput", K::Input, false},
    {"CR15PropInput", K::Input, false},
    {"CR15NetVar", K::Variable, false},
    {"CBlackboard", K::Variable, false},
    {"CR15NetBitField", K::Variable, false},
    {"CTag", K::Variable, false},
    {"CR15Tag", K::Variable, false},
    {"CR15NetAIWaypoint", K::Waypoint, false},
    {"CR15PlayerNav", K::Navigation, false},
    {"CSVOPathPlanner", K::Navigation, false},
    {"CRxAI", K::Navigation, false},
    {"CPositionSelection", K::Navigation, false},
    {"CLevelAABB", K::LevelBounds, false},
    {"CLODRegion", K::Lod, false},
    {"CActorLOD", K::Lod, false},
    {"CActorRegionLOD", K::Lod, false},
    {"CComponentLOD", K::Lod, false},
    {"CComponentRegionLOD", K::Lod, false},
    {"CDynamicLODRegionTarget", K::Lod, false},
    {"CR15NetGhostLOD", K::Lod, false},
    {"CFrustumCull", K::Culling, false},
    {"COcclusionCull", K::Culling, false},
    {"COccluderMesh", K::Culling, false},
    {"CBoundingSphere", K::Culling, false},
    {"CActorJuggler", K::Streaming, false},
    {"CR15NetPooledActor", K::Streaming, false},
    {"CR15NetPackageDownload", K::Streaming, false},
    {"CJsonConfig", K::Config, false},
    {"CR15NetBalanceSettings", K::Config, false},
    {"CR15NetUISettings", K::Config, false},
    {"CR15SettingsTranslator", K::Config, false},
    {"CPlugin", K::Config, false},
};

// The F2 round-2 order (zone stem after the script stems), for set_lod_zone_stem_guard(false) only.
constexpr auto kStemsZoneLate = [] {
    std::array<GizmoKindStem, std::size(kStems)> s{};
    std::copy(std::begin(kStems), std::end(kStems), s.begin());
    const auto zone = std::find_if(s.begin(), s.end(), [](const GizmoKindStem& r) { return r.kind == K::LodZone; });
    const auto script = std::find_if(s.begin(), s.end(), [](const GizmoKindStem& r) { return r.kind == K::Script; });
    std::rotate(zone, zone + 1, script + 1);
    return s;
}();

std::span<const GizmoKindStem> active_stems() noexcept {
    if (lod_zone_stem_guard()) return kStems;
    return kStemsZoneLate;
}

bool stem_matches(std::string_view type, const GizmoKindStem& s) noexcept {
    if (!type.starts_with(s.stem)) return false;
    return s.prefix || type.substr(s.stem.size()).starts_with("CR");
}

bool type_is(std::string_view type, std::string_view stem) noexcept {
    return stem_matches(type, {stem, K::Other, false});
}

u16 stem_row(std::string_view type, std::span<const GizmoKindStem> stems) noexcept {
    if (type.empty()) return kNoRow;
    for (std::size_t row = 0; row < stems.size() && row < kNoRow; ++row) {
        if (stem_matches(type, stems[row])) return static_cast<u16>(row);
    }
    return kNoRow;
}

struct SystemFacts {
    u16              row{kNoRow};      // in active_stems()
    bool             neutral{};        // the actor's data resource: says nothing about what the actor is
    bool             transform{};      // CTransformCR: BareTransform when it is all the actor has
    bool             model{};          // carries a model asset at field 21
    std::string_view type;
};

SystemFacts facts_of(CsNameHash system) {
    SystemFacts f;
    f.type = gizmo_type_name(system);
    f.neutral = system == codecs::actor_extras_system();
    f.row = stem_row(f.type, active_stems());
    f.transform = type_is(f.type, "CTransform");
    f.model = type_is(f.type, "CStaticInstanceModel") || type_is(f.type, "CInstanceModel") || type_is(f.type, "CModel");
    return f;
}

GizmoKind kind_from_rows(u16 best_row, bool any, bool all_transform, std::span<const GizmoKindStem> stems) noexcept {
    if (best_row != kNoRow) return stems[best_row].kind;
    return any && all_transform ? K::BareTransform : K::Other;
}

std::string_view display_type(std::string_view type) noexcept {
    if (type.ends_with("Win10")) type.remove_suffix(5);
    return type;
}

Vec3 normalized(Vec3 v) noexcept {
    const f32 length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (!(length > 0.f) || !std::isfinite(length)) return {};
    return {v.x / length, v.y / length, v.z / length};
}

u8 channel(f32 v) noexcept { return static_cast<u8>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); }
u32 rgba(f32 r, f32 g, f32 b) noexcept {
    return 0xFF000000u | (static_cast<u32>(channel(b)) << 16) | (static_cast<u32>(channel(g)) << 8) | channel(r);
}

// The light's hue at full brightness: intensity lives in the inspector, the icon shows colour.
u32 light_tint(const Rgb& c) noexcept {
    const f32 peak = std::max({c.r, c.g, c.b});
    if (!(peak > 0.f) || !std::isfinite(peak)) return kGizmoTintLightDefault;
    auto encode = [](f32 linear) { return linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.f / 2.4f) - 0.055f; };
    return rgba(encode(c.r / peak), encode(c.g / peak), encode(c.b / peak));
}

u32 desaturate_half(u32 c) noexcept {
    u32 out = c & 0xFF000000u;
    for (u32 shift = 0; shift < 24; shift += 8) {
        const u32 a = (c >> shift) & 0xFF;
        const u32 b = (kGizmoSecondaryTarget >> shift) & 0xFF;
        out |= ((a + b + 1) / 2) << shift;
    }
    return out;
}

u32 team_tint(std::optional<gp::Team> team) noexcept {
    if (team == gp::Team::Blue) return kGizmoTintTeamBlue;
    if (team == gp::Team::Orange) return kGizmoTintTeamOrange;
    return kGizmoTintTeamNeutral;
}

// Primary categories above Secondary ones, then category order, then kind order: 12-bit, under 0x8000.
u16 priority_of(GizmoKind kind, GizmoCategory category) noexcept {
    const u32 tier = gizmo_tier_of(category) == GizmoTier::Primary ? 1 : 0;
    const u32 rank = (tier * kGizmoCategoryCount + (kGizmoCategoryCount - 1 - static_cast<u32>(category))) * 64
                     + (kGizmoKindCount - 1 - static_cast<u32>(kind));
    return static_cast<u16>(rank);
}

GizmoKind light_kind(const LightView& v) noexcept {
    switch (v.kind) {
    case LightKind::Point: return K::PointLight;
    case LightKind::Spot: return K::SpotLight;
    case LightKind::Directional: return v.sun ? K::SunLight : K::DirectionalLight;
    }
    return K::PointLight;
}

std::string light_label(const LightView& v) {
    switch (light_kind(v)) {
    case K::SpotLight: return "Spot light";
    case K::DirectionalLight: return "Sunlight";
    case K::SunLight: return "Sun";
    default: return "Point light";
    }
}

std::string light_value(const LightView& v) {
    char text[64];
    if (v.kind == LightKind::Spot) {
        std::snprintf(text, sizeof text, "%.0f\xC2\xB0 \xC2\xB7 %.1f m", v.cone_outer_deg, v.range);
    } else if (v.kind == LightKind::Point) {
        std::snprintf(text, sizeof text, "%.1f m", v.range);
    } else {
        return {};
    }
    return text;
}

std::string actor_display_name(const model::Actor& actor) {
    return shown_object_name(actor);
}

bool has_model_asset(const model::Actor& actor, const std::unordered_map<u64, SystemFacts>& facts) {
    for (const model::ComponentInstance& comp : actor.components) {
        if (!facts.at(static_cast<u64>(comp.system)).model) continue;
        for (const auto& field : comp.fields) {
            if (field.first != kModelAssetField) continue;
            const Symbol64* symbol = std::get_if<Symbol64>(&field.second.v);
            const u64 asset = symbol == nullptr ? 0 : static_cast<u64>(*symbol);
            if (asset != 0 && asset != ~0ull) return true;
        }
    }
    return false;
}

u32 utf8_codepoint(const char* s) noexcept {
    const auto* b = reinterpret_cast<const unsigned char*>(s);
    if (b[0] < 0x80) return b[0];
    if ((b[0] & 0xE0) == 0xC0) return ((b[0] & 0x1Fu) << 6) | (b[1] & 0x3Fu);
    if ((b[0] & 0xF0) == 0xE0) return ((b[0] & 0x0Fu) << 12) | ((b[1] & 0x3Fu) << 6) | (b[2] & 0x3Fu);
    return ((b[0] & 0x07u) << 18) | ((b[1] & 0x3Fu) << 12) | ((b[2] & 0x3Fu) << 6) | (b[3] & 0x3Fu);
}

}  // namespace

std::optional<GizmoLine> gizmo_line(std::span<const u8> geometry) noexcept {
    if (geometry.size() < 32) return std::nullopt;
    Quat rot;
    Vec3 start;
    f32  length;
    std::memcpy(&rot, geometry.data(), sizeof rot);
    std::memcpy(&start, geometry.data() + 16, sizeof start);
    std::memcpy(&length, geometry.data() + 28, sizeof length);
    const Vec3 u{rot.x, rot.y, rot.z};
    const auto cross = [](Vec3 a, Vec3 b) { return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const Vec3 t = cross(u, {0.f, 0.f, 2.f * length});
    const Vec3 ut = cross(u, t);
    const Vec3 end{start.x + rot.w * t.x + ut.x, start.y + rot.w * t.y + ut.y, start.z + length + rot.w * t.z + ut.z};
    const auto finite = [](Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!finite(start) || !finite(end)) return std::nullopt;
    return GizmoLine{start, end};
}

std::optional<Vec3> gizmo_shape_anchor(u8 shapelists_array, std::span<const u8> geometry) noexcept {
    if (shapelists_array == 1) {
        const std::optional<GizmoLine> line = gizmo_line(geometry);
        if (!line) return std::nullopt;
        return Vec3{(line->start.x + line->end.x) * 0.5f, (line->start.y + line->end.y) * 0.5f, (line->start.z + line->end.z) * 0.5f};
    }
    if (shapelists_array > 3 || geometry.size() < sizeof(Vec3)) return std::nullopt;
    Vec3 p;
    std::memcpy(&p, geometry.data(), sizeof p);
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return std::nullopt;
    return p;
}

std::span<const GizmoKindStem> gizmo_kind_stems() noexcept { return kStems; }

std::string_view gizmo_type_name(CsNameHash system) noexcept {
    if (system == codecs::actor_extras_system()) return "CActorDataResourceWin10";
    if (const codecs::CrEmitter* e = codecs::cr_emitter_for_system(system); e != nullptr && !e->type_name.empty()) return e->type_name;
    if (const registry::CrLayout* l = registry::cr_layout_for_system(system); l != nullptr && !l->type_name.empty()) return l->type_name;
    if (const codecs::ComponentSpaceKey* k = codecs::component_space_key(system); k != nullptr) return k->type_name;
    return {};
}

GizmoKind gizmo_kind_of(std::span<const CsNameHash> systems, std::span<const GizmoKindStem> stems) noexcept {
    u16  best = kNoRow;
    bool any = false, all_transform = true;
    for (const CsNameHash system : systems) {
        if (system == codecs::actor_extras_system()) continue;
        const std::string_view type = gizmo_type_name(system);
        best = std::min(best, stem_row(type, stems));
        any = true;
        all_transform = all_transform && type_is(type, "CTransform");
    }
    return kind_from_rows(best, any, all_transform, stems);
}

GizmoKind gizmo_kind_of(std::span<const CsNameHash> systems) noexcept { return gizmo_kind_of(systems, kStems); }

std::vector<GizmoKind> gizmo_kinds_of(const model::Document& doc) {
    struct Part {
        u16  row{};
        bool transform{};
    };
    std::unordered_map<u64, Part> parts;   // each component type is looked up once
    std::vector<GizmoKind>        kinds;
    kinds.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) {
        u16  best = kNoRow;
        bool any = false, all_transform = true;
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system == codecs::actor_extras_system()) continue;
            const auto [part, added] = parts.try_emplace(static_cast<u64>(comp.system));
            if (added) {
                const std::string_view type = gizmo_type_name(comp.system);
                part->second = {stem_row(type, kStems), type_is(type, "CTransform")};
            }
            best = std::min(best, part->second.row);
            any = true;
            all_transform = all_transform && part->second.transform;
        }
        kinds.push_back(kind_from_rows(best, any, all_transform, kStems));
    }
    return kinds;
}

GizmoCategory gizmo_category_of(GizmoKind kind) noexcept { return gizmo_style(kind).category; }

GizmoTier gizmo_tier_of(GizmoCategory category) noexcept {
    switch (category) {
    case GizmoCategory::Logic:
    case GizmoCategory::Navigation:
    case GizmoCategory::Decals:
    case GizmoCategory::Helpers:
    case GizmoCategory::Other: return GizmoTier::Secondary;
    default: return GizmoTier::Primary;
    }
}

std::span<const ImWchar> gizmo_icon_codepoints() noexcept {
    static const std::vector<ImWchar> codepoints = [] {
        std::vector<ImWchar> out;
        for (std::size_t k = 0; k < kGizmoKindCount; ++k) {
            const char* icon = gizmo_style(static_cast<GizmoKind>(k)).icon;
            if (icon != nullptr && icon[0] != '\0') out.push_back(static_cast<ImWchar>(utf8_codepoint(icon)));
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }();
    return codepoints;
}

void GizmoModel::rebuild(const GizmoInputs& in) {
    items_.clear();
    labels_.clear();
    values_.clear();
    lights_.clear();
    light_item_.clear();
    light_owner_.clear();
    shapes_.clear();
    shape_groups_.clear();
    actor_slot_.clear();
    lights_of_.clear();
    parts_of_.clear();
    counts_.fill(0);
    diagnostics_.clear();
    ++revision_;
    if (in.doc == nullptr) return;
    const model::Document& doc = *in.doc;
    const u32 placements = in.scene != nullptr ? in.scene->actor_instances : 0;

    std::unordered_map<u32, u32> actor_index;
    actor_index.reserve(doc.actors.size());
    for (u32 i = 0; i < doc.actors.size(); ++i) actor_index.emplace(static_cast<u32>(doc.actors[i].id), i);

    // §5.2 pips: the Docked canvases an actor draws (one per distinct canvas, U0's duplicate collapse).
    std::unordered_map<u32, u32> hud_canvases;
    if (in.canvases != nullptr) {
        for (const CanvasRow& row : in.canvases->rows) {
            if (row.mode == CanvasMode::Free && row.placement == CanvasPlacement::Docked && row.duplicate_of == CanvasRow::kNone) {
                ++hud_canvases[static_cast<u32>(row.actor)];
            }
        }
    }
    auto owner_placed = [&](const model::Actor& actor) {
        return (in.stock_nodeids != nullptr && !in.stock_nodeids->contains(static_cast<u64>(actor.nodeid)))
               || (in.touched != nullptr && in.touched->contains(static_cast<u32>(actor.id)));
    };
    auto add_item = [&](GizmoItem item, std::string label, std::string value) {
        if (gizmo_tier_of(item.category) == GizmoTier::Secondary) item.tint = desaturate_half(item.tint);
        item.tier = gizmo_tier_of(item.category);
        item.priority = static_cast<u16>(priority_of(item.kind, item.category) | (item.owner_placed ? kOwnerPlacedPriority : 0));
        ++counts_[static_cast<std::size_t>(item.category)];
        items_.push_back(item);
        labels_.push_back(std::move(label));
        values_.push_back(std::move(value));
        return static_cast<u32>(items_.size() - 1);
    };

    Result<std::vector<LightView>> views = light_views(doc);
    if (!views.ok()) diagnostics_.insert(diagnostics_.end(), views.diagnostics().begin(), views.diagnostics().end());
    static_assert(std::is_trivially_copyable_v<codecs::SceneLight> && sizeof(codecs::SceneLight) == model::kSceneLightRowBytes);
    if (views.ok()) {
        lights_.reserve(views.value().size());
        for (const LightView& v : views.value()) {
            const model::SceneLight& light = doc.lights[v.row];
            GizmoLight& g = lights_.emplace_back();
            g.row = v.row;
            g.id = model::light_engine_id(light);
            std::memcpy(&g.row_data, light.row.data(), sizeof g.row_data);
            g.row_data.position = v.world.pos;
            g.row_data.direction = v.direction;
            g.row_data.orientation = {v.world.rot.x, v.world.rot.y, v.world.rot.z, v.world.rot.w};
            std::optional<u32> owner_index;
            if (light.attached_to) {
                if (const auto it = actor_index.find(static_cast<u32>(*light.attached_to)); it != actor_index.end()) {
                    g.owner = light.attached_to;
                    owner_index = it->second;
                    lights_of_[static_cast<u32>(*light.attached_to)].push_back(static_cast<u32>(lights_.size() - 1));
                }
            }
            g.owner_candidates = g.owner ? 1 : 0;
            light_owner_.push_back(owner_index);
        }
    }

    const gp::Gameplay pieces = gp::read_gameplay(doc);
    const gp::Mode mode = !pieces.goals.empty() ? gp::Mode::Arena : pieces.trigger_bindings > 0 ? gp::Mode::Combat : gp::Mode::Social;
    std::unordered_map<u32, const gp::Spawn*> spawn_of;
    for (const gp::Spawn& s : pieces.spawns) spawn_of.emplace(static_cast<u32>(s.actor), &s);
    std::unordered_map<u32, const gp::Goal*> goal_of;
    for (const gp::Goal& g : pieces.goals) goal_of.emplace(static_cast<u32>(g.actor), &g);

    std::unordered_map<u64, SystemFacts> facts;
    for (u32 i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& actor = doc.actors[i];
        u16  best = kNoRow;
        bool classified = false, all_transform = true;
        std::string type_names;
        u32 named = 0;
        for (const model::ComponentInstance& comp : actor.components) {
            auto [it, added] = facts.try_emplace(static_cast<u64>(comp.system));
            if (added) it->second = facts_of(comp.system);
            if (!it->second.neutral) {
                best = std::min(best, it->second.row);
                classified = true;
                all_transform = all_transform && it->second.transform;
            }
            if (named < 3) {
                const std::string_view type = display_type(it->second.type);
                type_names += (named++ == 0 ? "" : ", ") + (type.empty() ? shown_symbol(static_cast<u64>(comp.system)) : std::string(type));
            }
        }
        const auto owned = lights_of_.find(static_cast<u32>(actor.id));
        // An effect, billboard, sound or decal on an actor with no icon of its own (a mesh actor) gets one icon
        // per row, so it can be clicked; with an icon of its own, the actor's card list already holds the row.
        const auto add_part_icons = [&] {
            for (u32 c = 0; c < actor.components.size(); ++c) {
                const SystemFacts& f = facts.at(static_cast<u64>(actor.components[c].system));
                if (f.neutral || f.row == kNoRow) continue;
                const GizmoKind part = active_stems()[f.row].kind;
                if (part != K::Effect && part != K::Billboard && part != K::Sound && part != K::AmbientSound && part != K::Decal) continue;
                const GizmoStyle& style = gizmo_style(part);
                GizmoItem item;
                item.ref = {GizmoRef::Type::Actor, static_cast<u32>(actor.id), static_cast<u64>(actor.nodeid)};
                item.kind = part;
                item.category = style.category;
                item.tint = style.base_tint;
                item.position = actor.transform.pos;
                item.forward = normalized(render::affine_vector(render::affine_from_trs(actor.transform), kFacingAxis));
                item.placement = i < placements ? i : kNone;
                item.owner_placed = owner_placed(actor);
                item.component = c;
                const char* label = part == K::Effect         ? "Particle effect"
                                    : part == K::Sound        ? "Sound"
                                    : part == K::AmbientSound ? "Ambient sound"
                                    : part == K::Decal        ? "Decal"
                                    : type_is(f.type, "CBillboard") ? "Billboard"
                                                                    : "Dock to view";
                parts_of_[static_cast<u32>(actor.id)].push_back(add_item(item, label, {}));
            }
        };
        const bool marker = !has_model_asset(actor, facts);
        if (!marker) {
            if (owned != lights_of_.end()) actor_slot_[static_cast<u32>(actor.id)] = {i, kNone};
            add_part_icons();
            continue;
        }
        const GizmoKind kind = kind_from_rows(best, classified, all_transform, active_stems());
        // §5.2 F5: a light on a bare or unclassified marker stands for the actor, one icon per actor.
        if (owned != lights_of_.end() && (kind == K::BareTransform || kind == K::Other)) {
            actor_slot_[static_cast<u32>(actor.id)] = {i, kNone};
            add_part_icons();
            continue;
        }
        const GizmoStyle& style = gizmo_style(kind);
        GizmoItem item;
        item.ref = {GizmoRef::Type::Actor, static_cast<u32>(actor.id), static_cast<u64>(actor.nodeid)};
        item.kind = kind;
        item.category = style.category;
        item.tint = style.base_tint;
        item.position = actor.transform.pos;
        item.forward = normalized(render::affine_vector(render::affine_from_trs(actor.transform), kFacingAxis));
        item.placement = i < placements ? i : kNone;
        item.owner_placed = owner_placed(actor);
        if (owned != lights_of_.end()) {
            item.pips |= kPipLights;
            item.pip_count = static_cast<u8>(std::min<std::size_t>(owned->second.size(), 255));
        }
        const auto hud = hud_canvases.find(static_cast<u32>(actor.id));
        if (hud != hud_canvases.end()) {
            item.pips |= kPipHud;
            if (owned == lights_of_.end()) item.pip_count = static_cast<u8>(std::min<u32>(hud->second, 255));
        }
        std::string label;
        std::string value;
        switch (kind) {
        case K::SpawnPoint:
            if (const auto s = spawn_of.find(static_cast<u32>(actor.id)); s != spawn_of.end()) {
                label = gp::spawn_label(*s->second, mode);
                value = std::string(gp::team_name(s->second->team));
                item.tint = team_tint(s->second->team);
            }
            break;
        case K::Goal:
            if (const auto g = goal_of.find(static_cast<u32>(actor.id)); g != goal_of.end()) {
                label = g->second->team ? std::string(gp::team_name(*g->second->team)) + " goal" : std::string("Goal");
                item.tint = team_tint(g->second->team);
            }
            break;
        case K::Disc: label = "Disc"; break;
        case K::SpectatorCamera:
            if (hud != hud_canvases.end()) value = "HUD: " + std::to_string(hud->second) + (hud->second == 1 ? " canvas" : " canvases");
            break;
        case K::KillVolume: label = "Kill zone"; break;
        case K::CaptureVolume: label = "Capture volume"; break;
        case K::VolumeQuery: label = "Player-in-volume query"; break;
        case K::Sound:
        case K::AmbientSound: label = "Sound"; break;
        case K::Input: label = "Controller input"; break;
        case K::Waypoint: label = "AI waypoint"; break;
        case K::LevelBounds: label = "Level bounds"; break;
        case K::LodZone: label = "LOD zone"; break;
        case K::Lod:
        case K::Culling:
        case K::Streaming:
        case K::Config:
            for (const model::ComponentInstance& comp : actor.components) {
                const SystemFacts& f = facts.at(static_cast<u64>(comp.system));
                if (f.row == best) {
                    label = std::string(display_type(f.type));
                    break;
                }
            }
            break;
        case K::Other: label = type_names.empty() ? std::string("No components") : type_names; break;
        default: break;
        }
        if (label.empty()) label = actor_display_name(actor);
        actor_slot_[static_cast<u32>(actor.id)] = {i, add_item(item, std::move(label), std::move(value))};
    }

    light_item_.resize(lights_.size(), kNone);
    if (views.ok()) {
        const bool from_scratch = in.stock_nodeids != nullptr && in.stock_nodeids->empty();
        for (u32 li = 0; li < lights_.size(); ++li) {
            const GizmoLight& g = lights_[li];
            const LightView& v = views.value()[li];
            const GizmoKind kind = light_kind(v);
            GizmoItem item;
            item.kind = kind;
            item.category = GizmoCategory::Lights;
            item.tint = light_tint(v.colour_linear);
            item.position = v.world.pos;
            item.forward = v.direction;
            item.light = li;
            std::string label = light_label(v);
            if (g.owner) {
                const model::Actor& owner = doc.actors[*light_owner_[li]];
                item.ref = {GizmoRef::Type::Actor, static_cast<u32>(owner.id), static_cast<u64>(owner.nodeid)};
                item.owner_placed = owner_placed(owner);
                label += " (" + actor_display_name(owner) + ")";
            } else {
                item.ref = {GizmoRef::Type::Light, g.row, g.id};
                item.owner_placed = from_scratch;
            }
            light_item_[li] = add_item(item, std::move(label), light_value(v));
        }
    }

    Result<codecs::ShapeSet> shape_set = codecs::compose_shape_set(doc);
    if (!shape_set.ok()) {
        diagnostics_.insert(diagnostics_.end(), shape_set.diagnostics().begin(), shape_set.diagnostics().end());
        return;
    }
    std::unordered_map<u64, ActorId> shape_owner;
    for (const model::Actor& actor : doc.actors) {
        if (!actor.scene_node) continue;
        for (const model::SceneShape& s : actor.scene_node->shapes) shape_owner.emplace(s.key, actor.id);
    }
    // F2: a detail zone's shapes are level-owned (no scene node parents them); the zone that names one owns it here,
    // so selecting the zone highlights them and they draw no separate shape group.
    std::unordered_map<u64, ActorId> zone_shape_owner;
    if (lod_zone_owner_guard()) {
        for (const model::Actor& actor : doc.actors) {
            for (const model::ComponentInstance& comp : actor.components) {
                if (!type_is(facts.at(static_cast<u64>(comp.system)).type, "CComponentLODZone")) continue;
                for (const u64 name : lod_zone_shape_names(comp)) zone_shape_owner.emplace(name, actor.id);
            }
        }
    }
    const auto owner_of = [&](const codecs::ShapeRef& ref) -> std::optional<ActorId> {
        if (const auto it = shape_owner.find(ref.key); it != shape_owner.end()) return it->second;
        if (const auto it = zone_shape_owner.find(ref.key); it != zone_shape_owner.end()) return it->second;
        if (const auto it = zone_shape_owner.find(ref.map1_key); ref.map1_key != 0 && it != zone_shape_owner.end()) return it->second;
        return std::nullopt;
    };
    struct GroupKey {
        u32 owner;
        u64 map1;
        bool operator==(const GroupKey&) const = default;
    };
    struct GroupHash {
        std::size_t operator()(const GroupKey& k) const noexcept { return std::hash<u64>{}(k.map1 * 0x9E3779B97F4A7C15ull ^ k.owner); }
    };
    std::unordered_map<GroupKey, u32, GroupHash> group_of;
    shapes_.reserve(shape_set.value().shapes.size());
    for (codecs::ShapeRef& ref : shape_set.value().shapes) {
        const std::optional<ActorId> owner = owner_of(ref);
        const GroupKey key{owner ? static_cast<u32>(*owner) : kNone, ref.map1_key};
        const auto [git, added] = group_of.try_emplace(key, static_cast<u32>(shape_groups_.size()));
        if (added) shape_groups_.push_back({ref.map1_key, {}, {}, owner});
        shape_groups_[git->second].shapes.push_back(static_cast<u32>(shapes_.size()));
        shapes_.push_back({ref.index, ref.map1_key, ref.shapelists_array, std::move(ref.geometry), owner});
    }
    for (u32 gi = 0; gi < shape_groups_.size(); ++gi) {
        GizmoShapeGroup& group = shape_groups_[gi];
        const std::optional<Vec3> centre = centre_of(group);
        if (!centre) continue;
        group.centre = *centre;
        if (group.owner) continue;
        GizmoItem item;
        item.ref = {GizmoRef::Type::ShapeGroup, gi, group.key};
        item.kind = K::ShapeGroup;
        item.category = GizmoCategory::Volumes;
        item.tint = gizmo_style(K::ShapeGroup).base_tint;
        item.position = group.centre;
        item.owner_placed = in.stock_nodeids != nullptr && in.stock_nodeids->empty();
        add_item(item, "Shape group", std::to_string(group.shapes.size()) + (group.shapes.size() == 1 ? " shape" : " shapes"));
    }
}

std::optional<Vec3> GizmoModel::centre_of(const GizmoShapeGroup& group) const noexcept {
    Vec3 centre{};
    u32  anchored = 0;
    for (const u32 s : group.shapes) {
        const std::optional<Vec3> p = gizmo_shape_anchor(shapes_[s].array, shapes_[s].geometry);
        if (!p) continue;
        const f32 n = static_cast<f32>(++anchored);
        centre = {centre.x + (p->x - centre.x) / n, centre.y + (p->y - centre.y) / n, centre.z + (p->z - centre.z) / n};
    }
    return anchored == 0 ? std::nullopt : std::optional<Vec3>(centre);
}

bool GizmoModel::follow_moved(const model::Document& doc, std::span<const ActorId> moved) {
    const auto placed_by_owner = [](GizmoItem& item) {
        item.owner_placed = true;
        item.priority |= kOwnerPlacedPriority;
    };
    const auto place = [&](GizmoItem& item, const model::Actor& actor) {
        item.position = actor.transform.pos;
        item.forward = normalized(render::affine_vector(render::affine_from_trs(actor.transform), kFacingAxis));
        placed_by_owner(item);
    };
    for (const ActorId id : moved) {
        if (const auto parts = parts_of_.find(static_cast<u32>(id)); parts != parts_of_.end()) {
            for (const u32 p : parts->second) {
                if (items_[p].placement < doc.actors.size()) place(items_[p], doc.actors[items_[p].placement]);
            }
        }
        const auto slot = actor_slot_.find(static_cast<u32>(id));
        if (slot == actor_slot_.end() || slot->second.actor_index >= doc.actors.size()) continue;
        const model::Actor& actor = doc.actors[slot->second.actor_index];
        if (slot->second.item != kNone) place(items_[slot->second.item], actor);
        for (const u32 li : lights_of(id)) {
            const Trs& local = doc.lights[lights_[li].row].pose;
            const Quat rot = inspect::quat_mul(actor.transform.rot, local.rot);
            codecs::SceneLight& row = lights_[li].row_data;
            row.position = render::affine_point(render::affine_from_trs(actor.transform), local.pos);
            row.direction = light_direction(rot);
            row.orientation = {rot.x, rot.y, rot.z, rot.w};
            if (light_item_[li] == kNone) continue;
            GizmoItem& item = items_[light_item_[li]];
            item.position = row.position;
            item.forward = row.direction;
            placed_by_owner(item);
        }
    }
    ++revision_;

    Result<codecs::ShapeSet> set = codecs::compose_shape_set(doc);
    if (!set.ok() || set.value().shapes.size() != shapes_.size()) return false;
    for (std::size_t s = 0; s < shapes_.size(); ++s) {
        codecs::ShapeRef& ref = set.value().shapes[s];
        if (ref.map1_key != shapes_[s].group_key || ref.shapelists_array != shapes_[s].array) return false;
        shapes_[s].geometry = std::move(ref.geometry);
    }
    for (GizmoShapeGroup& group : shape_groups_) group.centre = centre_of(group).value_or(group.centre);
    for (GizmoItem& item : items_) {
        if (item.ref.type == GizmoRef::Type::ShapeGroup) item.position = shape_groups_[item.ref.value].centre;
    }
    return true;
}

std::span<const GizmoItem> GizmoModel::items() const noexcept { return items_; }
std::span<const GizmoLight> GizmoModel::lights() const noexcept { return lights_; }
std::span<const GizmoShape> GizmoModel::shapes() const noexcept { return shapes_; }
std::span<const GizmoShapeGroup> GizmoModel::shape_groups() const noexcept { return shape_groups_; }

std::span<const u32> GizmoModel::lights_of(ActorId owner) const noexcept {
    const auto it = lights_of_.find(static_cast<u32>(owner));
    if (it == lights_of_.end()) return {};
    return it->second;
}

u32 GizmoModel::count(GizmoCategory category) const noexcept {
    const auto at = static_cast<std::size_t>(category);
    return at < counts_.size() ? counts_[at] : 0;
}

std::size_t GizmoModel::index_of(const GizmoItem& item) const noexcept {
    if (!items_.empty() && &item >= items_.data() && &item < items_.data() + items_.size()) return static_cast<std::size_t>(&item - items_.data());
    for (std::size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].ref == item.ref && items_[i].light == item.light) return i;
    }
    return items_.size();
}

std::string GizmoModel::label(const GizmoItem& item) const {
    const std::size_t at = index_of(item);
    return at < labels_.size() ? labels_[at] : std::string();
}

std::string GizmoModel::value(const GizmoItem& item) const {
    const auto kind = static_cast<std::size_t>(item.kind);
    if (kind < providers_.size() && providers_[kind]) return providers_[kind](item);
    const std::size_t at = index_of(item);
    return at < values_.size() ? values_[at] : std::string();
}

const std::vector<Diagnostic>& GizmoModel::diagnostics() const& noexcept { return diagnostics_; }
u64 GizmoModel::revision() const noexcept { return revision_; }

void GizmoModel::set_value_provider(GizmoKind kind, ValueProvider provider) {
    const auto at = static_cast<std::size_t>(kind);
    if (at < providers_.size()) providers_[at] = std::move(provider);
}

}  // namespace echo::ui
