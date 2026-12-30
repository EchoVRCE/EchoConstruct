// The Details panel (UX.md section 6): the name line, Position and size, then the sections of what is selected. One path
// for one object and for many: a section shows when every selected object has it, and each edit is one undo step.
// The bodies come from inspector_bodies.hpp, details_sections.hpp and the packets' ux6_parts.hpp.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <imgui.h>

#include <echo/document-model/physics.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <ui/inspect.hpp>
#include <ui/light_groups.hpp>
#include <ui/move_edit.hpp>
#include <ui/quest_report_view.hpp>
#include <ui/scene_groups.hpp>
#include <ui/shell_layout.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/ux6_parts.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/vis_zone_panel.hpp>
#include <ui/zone_actions.hpp>

#include <ui/object_names.hpp>

#include "add_catalog.hpp"
#include "collision_overlay_ui.hpp"
#include "commands.hpp"
#include "component_suggestions.hpp"
#include "details_sections.hpp"
#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "inspector_bodies.hpp"
#include "light_overlay.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "volumetric_light_ui.hpp"
#include "zone_actions_card.hpp"

namespace echo::shell {
namespace {

using QuestKind = model::QuestActorOverride::Kind;

// ---- What a thing is

enum class Kind : u8 { Prop, Marker, Spawn, Goal, Zone, Screen, Sound, Effect, Light, Count };

struct KindText {
    const char* icon;
    const char* one;
    const char* many;
};
constexpr KindText kKinds[] = {
    {ICON_LC_BOX, "Prop", "props"},          {ICON_LC_MAP_PIN, "Marker", "markers"}, {ICON_LC_MAP_PIN, "Spawn point", "spawn points"},
    {ICON_LC_GOAL, "Goal", "goals"},         {ICON_LC_SQUARE_DASHED, "Zone", "zones"}, {ICON_LC_MONITOR, "Screen", "screens"},
    {ICON_LC_VOLUME_2, "Sound", "sounds"},   {ICON_LC_SPARKLES, "Effect", "effects"}, {ICON_LC_LIGHTBULB, "Light", "lights"},
};
static_assert(std::size(kKinds) == static_cast<std::size_t>(Kind::Count));
const KindText& text_of(Kind kind) { return kKinds[static_cast<std::size_t>(kind)]; }

template <std::size_t N>
bool one_of(std::string_view type, const std::string_view (&types)[N]) {
    return std::ranges::find(types, type) != std::end(types);
}

constexpr std::string_view kTeamTypes[] = {"CTeamCR", "CR15TeamCR"};
constexpr std::string_view kScreenTypes[] = {"CCanvasUICR", "CSharedCanvasUICR"};
constexpr std::string_view kZoneTypes[] = {"CCheckpointCR", "CR15KillVolCR", "CR15NetCaptureVolumeCR"};   // zones with settings of their own
constexpr std::string_view kSoundTypes[] = {"CSoundCR", "CAmbientSoundCR"};
constexpr std::string_view kEffectTypes[] = {"CParticleEffectCR", "CBillboardCR", "CDecalCR"};
constexpr std::string_view kModelTypes[] = {"CStaticInstanceModelCR", "CInstanceModelCR", "CModelCR", "CTextureOverrideCR"};
constexpr std::string_view kPhysicsTypes[] = {"CPhysicsCR", "CR15NetPhysicsCR", "CR15CollisionCR", "CMaterialTypeCR"};
// What an object does, in words a map maker uses. Every other component is engine plumbing and sits in Advanced.
constexpr std::string_view kBehaviourTypes[] = {
    "CEventCR", "CCheckpointCR", "CR15KillVolCR", "CR15NetCaptureVolumeCR", "CR15ButtonInteractCR", "CAnimationCR", "CPlatformCR", "CR15PlatformCR",
    "CR15NetFollowPlayerCR", "CR15FlagCR", "CR15FlagBaseCR", "CR15SpawnPointCR", "CR15BounceCR", "CR15DampenerCR", "CR15NetFrisbeeTrailCR",
    "CR15NetGunCR", "CR15NetBulletCR", "CR15NetMagazineCR", "CR15NetExplosionCR", "CR15NetAimAssistCR", "CR15NetAutoTargetCR",
    "CR15NetDamageableCR", "CTeamCR", "CR15TeamCR", "CR15FrisbeeCR", "CR15ImpulseToHandTouchTypeCR", "CR15DialoguePOICR",
    "CR15NetSensorTargetCR", "CR15NetDynamicCoverCR", "CR15TriggerCR", "CModelSwapperCR", "CR15NetSpectatorCameraCR", "CR15PropInputCR",
    "CR15NetRewardItemCR", "CR15NetHoloBitCR", "CR15TouchInteractCR", "CR15NetTouchInteractCR", "CR15SyncGrabCR", "CR15ParentedConstraintCR",
    "CR15RigidAttachConstraintCR", "CSoundCR", "CAmbientSoundCR", "CParticleEffectCR", "CBillboardCR", "CDecalCR", "CR15NetPayloadCR",
    "CR15NetTrackMoverCR", "CR15TrackPointCR",
};

std::string_view type_of(const model::ComponentInstance& component) {
    const ui::inspect::ComponentEditor* editor = ui::inspect::editor_for(component.system);
    return editor != nullptr ? editor->type_name : std::string_view();
}

bool has_script(const model::Actor& actor) {
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return type_of(c) == "CScriptCR"; });
}

Kind kind_of(const model::Actor& actor) {
    const auto has = [&](auto&& wanted) {
        return std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) { return wanted(type_of(c)); });
    };
    if (has([](std::string_view t) { return t == "CR15FlagBaseCR"; })) return Kind::Goal;
    if (has([](std::string_view t) { return t == "CR15SpawnPointCR"; })) return Kind::Spawn;
    if (has([](std::string_view t) { return one_of(t, kScreenTypes); })) return Kind::Screen;
    if (ui::actor_model_asset(actor) != 0) return Kind::Prop;   // a door that makes a sound is still a door
    if (has([](std::string_view t) { return t == "CEventCR" || one_of(t, kZoneTypes); })) return Kind::Zone;
    if (has([](std::string_view t) { return one_of(t, kSoundTypes); })) return Kind::Sound;
    if (has([](std::string_view t) { return one_of(t, kEffectTypes); })) return Kind::Effect;
    return Kind::Marker;
}

// The components a kind shows in a section of its own.
bool own_card(Kind kind, std::string_view type) {
    switch (kind) {
    case Kind::Goal: return type == "CR15FlagBaseCR" || one_of(type, kTeamTypes);
    case Kind::Spawn: return type == "CR15SpawnPointCR" || one_of(type, kTeamTypes);
    case Kind::Screen: return one_of(type, kScreenTypes);
    case Kind::Zone: return one_of(type, kZoneTypes) || one_of(type, kTeamTypes);
    case Kind::Sound: return one_of(type, kSoundTypes);
    case Kind::Effect: return one_of(type, kEffectTypes);
    default: return false;
    }
}

bool has_behaviour_section(Kind kind) { return kind == Kind::Prop || kind == Kind::Marker; }

// ---- What is selected, worked out when the selection or the map changes

struct Behaviour {
    CsNameHash  system{};
    std::string name;
    std::size_t count{};
};

struct Picked {
    const ui::EditorController* controller{};
    u64                         generation{~u64{0}}, revision{}, looks{}, naming{}, names{};
    std::size_t                 publishes{}, side_edits{};
    std::vector<ActorId>        selected_actors;   // in the selection's order, to notice a change
    std::vector<LightId>        lights;            // the last picked first, as `actors`
    std::vector<ActorId>        actors;

    std::array<std::size_t, static_cast<std::size_t>(Kind::Count)> counts{};
    std::optional<Kind>                                            kind;   // empty: more than one kind
    std::string                                                    name, name_hint;
    std::vector<ActorId>                                           like_actors;
    std::vector<LightId>                                           like_lights;
    ui::SharedPose                                                 pose;
    std::optional<Vec3>                                            unscaled;   // one object's size in metres at scale 1
    std::optional<u64>                                             moves_with;   // the shared parent's nodeid, 0 for none; empty: they differ
    std::optional<u64>                                             model;        // what every object draws; empty: none or several
    bool                                                           all_bodies{}, all_static{}, all_scripted{};
    std::optional<bool>                                            can_pick_up, moves_when_hit;
    std::string                                                    fixed;   // why one of them can never move; empty when all can
    std::vector<Behaviour>                                         behaviours;

    std::optional<bool>        on_quest, separate;
    std::optional<std::int8_t> quest_detail;
    std::optional<u64>         quest_model;

    std::size_t size() const { return actors.size() + lights.size(); }
};
Picked g_picked;

const model::Actor* actor_of(Shell& s, ActorId id) { return s.session().commands().editor().actor(id); }

// Folds one more value into what all share.
template <class T>
void share(std::optional<T>& shared, const T& value, bool first) {
    if (first) shared = value;
    else if (shared && *shared != value) shared.reset();
}

// ---- Rotation boxes. The angles are worked out from the stored turn, where 120 can read back as 180, 60, 180: the
// typed ones stay on show while an object still has the turn they made.

struct TypedAngles {
    Quat made;
    Vec3 angles;
};
std::vector<TypedAngles> g_typed_angles;
constexpr std::size_t    kMostTypedAngles = 64;

bool same_turn(const Quat& a, const Quat& b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; }

Vec3 angles_of(const Quat& turn) {
    for (const TypedAngles& typed : g_typed_angles)
        if (same_turn(typed.made, turn)) return typed.angles;
    return ui::euler_degrees_of(turn);
}

void read_pose(Shell& s, Picked& p) {
    p.pose = ui::shared_pose(s.controller, p.actors, p.lights);
    if (g_typed_angles.empty() || !p.lights.empty()) return;
    bool first = true;
    for (const ActorId id : p.actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr) continue;
        const Vec3   angles = angles_of(actor->transform.rot);
        const double axes[] = {angles.x, angles.y, angles.z};
        for (std::size_t axis = 0; axis < 3; ++axis) share(p.pose.rotation[axis], axes[axis], first);
        first = false;
    }
}

// The object's own box from the world box around it: the inverse of |R| applied to the world box's size. Nothing at a
// turn near 45 degrees, where many boxes share one world box.
std::optional<Vec3> unscaled_size(Shell& s, const model::Actor& actor) {
    if (!s.renderer || only_marker(s, actor.id)) return std::nullopt;   // the marker cube is no size of its own
    const std::optional<Aabb> box = ui::actor_bounds(s.renderer->live_scene(), actor.id);
    if (!box) return std::nullopt;
    const Quat& q = actor.transform.rot;
    const double m[3][3] = {{std::abs(1 - 2 * (q.y * q.y + q.z * q.z)), std::abs(2 * (q.x * q.y - q.z * q.w)), std::abs(2 * (q.x * q.z + q.y * q.w))},
                            {std::abs(2 * (q.x * q.y + q.z * q.w)), std::abs(1 - 2 * (q.x * q.x + q.z * q.z)), std::abs(2 * (q.y * q.z - q.x * q.w))},
                            {std::abs(2 * (q.x * q.z - q.y * q.w)), std::abs(2 * (q.y * q.z + q.x * q.w)), std::abs(1 - 2 * (q.x * q.x + q.y * q.y))}};
    const double world[] = {double(box->hi.x) - box->lo.x, double(box->hi.y) - box->lo.y, double(box->hi.z) - box->lo.z};
    const auto   minor = [&](int r, int c) {
        const int r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (c + 1) % 3, c2 = (c + 2) % 3;
        return m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1];
    };
    const double det = m[0][0] * minor(0, 0) + m[0][1] * minor(0, 1) + m[0][2] * minor(0, 2);
    if (std::abs(det) < 0.1) return std::nullopt;
    const Vec3& scale = actor.transform.scale;
    const float scales[] = {std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)};
    double      size[3]{};
    for (int axis = 0; axis < 3; ++axis) {
        for (int row = 0; row < 3; ++row) size[axis] += minor(row, axis) * world[row] / det;
        if (scales[axis] < 1e-4f || size[axis] < 0) return std::nullopt;
        size[axis] /= scales[axis];
    }
    return Vec3{static_cast<f32>(size[0]), static_cast<f32>(size[1]), static_cast<f32>(size[2])};
}

void read_quest(Shell& s, Picked& p) {
    struct Asked {
        bool        hidden{}, separate{};
        std::int8_t detail{};
        u64         model{};
    };
    std::map<u64, Asked> asked;
    for (const model::QuestActorOverride& o : s.controller.document().quest_overrides.actors) {
        Asked& a = asked[static_cast<u64>(o.actor)];
        if (o.kind == QuestKind::Hide) a.hidden = true;
        if (o.kind == QuestKind::KeepSeparate) a.separate = true;
        if (o.kind == QuestKind::LodBias) a.detail = o.lod_bias;
        if (o.kind == QuestKind::ReplaceAsset) a.model = o.asset;
    }
    bool first = true;
    for (const ActorId id : p.actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr) continue;
        const auto  at = asked.find(static_cast<u64>(actor->nodeid));
        const Asked mine = at == asked.end() ? Asked{} : at->second;
        share(p.on_quest, !mine.hidden, first);
        share(p.separate, mine.separate, first);
        share(p.quest_detail, mine.detail, first);
        share(p.quest_model, mine.model, first);
        first = false;
    }
}

void read_objects(Shell& s, Picked& p) {
    const model::Document& doc = s.controller.document();
    bool                   first = true;
    p.all_bodies = p.all_static = p.all_scripted = !p.actors.empty();
    for (const ActorId id : p.actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr) continue;
        ++p.counts[static_cast<std::size_t>(kind_of(*actor))];
        p.all_bodies &= model::physics::has_body(*actor);
        p.all_scripted &= has_script(*actor);
        share(p.can_pick_up, model::physics::is_grabbable(*actor), first);
        share(p.moves_when_hit, model::physics::is_networked(*actor), first);
        if (p.fixed.empty())
            if (const Status loose = s.controller.loose_refusal(id); !loose.ok()) p.fixed = loose.diagnostics().front().message;
        const std::optional<u64> model = importers::static_model_of(*actor);
        p.all_static &= model.has_value();
        share(p.model, model.value_or(0), first);
        const model::Actor* parent = actor->parent ? actor_of(s, *actor->parent) : nullptr;
        share(p.moves_with, parent != nullptr ? static_cast<u64>(parent->nodeid) : u64{0}, first);
        first = false;

        std::unordered_set<u64> seen;   // two rows of one type are one behaviour
        for (const model::ComponentInstance& c : actor->components) {
            if (!one_of(type_of(c), kBehaviourTypes) || !seen.insert(static_cast<u64>(c.system)).second) continue;
            const auto at = std::ranges::find(p.behaviours, c.system, &Behaviour::system);
            if (at != p.behaviours.end()) ++at->count;
            else p.behaviours.push_back({c.system, ui::component_display_name(c), 1});
        }
    }
    p.counts[static_cast<std::size_t>(Kind::Light)] = p.lights.size();
    for (std::size_t k = 0; k < p.counts.size(); ++k)
        if (p.counts[k] == p.size()) p.kind = static_cast<Kind>(k);
    if (p.model == u64{0}) p.model.reset();
    read_quest(s, p);

    if (p.size() != 1) return;
    if (!p.actors.empty()) {
        const model::Actor* actor = actor_of(s, p.actors.front());
        if (actor == nullptr) return;
        // A name somebody gave is text to edit; the editor's own is only the hint behind an empty box.
        if (s.selected < s.outline.size()) (s.outline[s.selected].renamed ? p.name : p.name_hint) = s.outline[s.selected].label;
        p.like_actors = ui::similar_actors(s.controller, p.actors, ui::SimilarBy::Type);
        p.unscaled = unscaled_size(s, *actor);
        return;
    }
    const auto light = std::ranges::find(doc.lights, p.lights.front(), &model::SceneLight::id);
    if (light == doc.lights.end()) return;
    p.name = ui::plain_light_name(light->name);
    p.name_hint = "Light";
    const LightKind       kind = model::read_fields(*light).kind;
    const ui::BakeHelpers helpers(s.session().derived_light_tags());
    const bool            helper = helpers.contains(*light);
    for (const model::SceneLight& other : doc.lights)
        if (model::read_fields(other).kind == kind && helpers.contains(other) == helper) p.like_lights.push_back(other.id);
}

std::unique_ptr<ui::MoveEdit> g_move;   // while a box here is being dragged

// Where a drag in the map holds things now. The document has their new places only once it ends.
std::unordered_map<u32, Trs> g_dragged_actors, g_dragged_lights;

void follow_drag(Shell& s, Picked& p) {
    static const ui::EditorController* watched = nullptr;
    if (watched != &s.controller) {
        watched = &s.controller;
        s.controller.on_preview([](ActorId id, const Trs& at) { g_dragged_actors.insert_or_assign(static_cast<u32>(id), at); });
        s.controller.on_light_preview([](LightId id, const Trs& at) { g_dragged_lights.insert_or_assign(static_cast<u32>(id), at); });
    }
    if (g_dragged_actors.empty() && g_dragged_lights.empty()) return;
    if (g_move || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        g_dragged_actors.clear();
        g_dragged_lights.clear();
        return read_pose(s, p);
    }
    std::vector<Trs> poses;
    for (const ActorId id : p.actors) {
        const auto at = g_dragged_actors.find(static_cast<u32>(id));
        if (at != g_dragged_actors.end()) poses.push_back(at->second);
        else if (const model::Actor* actor = actor_of(s, id)) poses.push_back(actor->transform);
    }
    for (const LightId id : p.lights)
        if (const auto at = g_dragged_lights.find(static_cast<u32>(id)); at != g_dragged_lights.end()) poses.push_back(at->second);
    if (!poses.empty()) p.pose = ui::shared_pose(poses, p.pose.has_scale);
}

// The selection, read again only after an edit, an undo, a rename or another pick.
const Picked& picked(Shell& s) {
    Picked&                        p = g_picked;
    const ui::EditorController&    c = s.controller;
    const std::span<const ActorId> actors = c.selection().actors();
    const std::span<const LightId> lights = c.selection().lights();
    const bool same_things = std::ranges::equal(p.selected_actors, actors) && p.lights.size() == lights.size()
                          && std::ranges::equal(p.lights.rbegin(), p.lights.rend(), lights.begin(), lights.end());
    if (same_things && p.controller == &c && p.generation == c.document_generation() && p.revision == c.edit_revision()
        && p.names == s.shown_revision() && p.publishes == c.counters().publishes && p.side_edits == c.counters().side_edits) {
        follow_drag(s, p);
        return p;
    }
    // Several objects that were only moved are still the same objects.
    if (same_things && p.size() > 1 && p.lights.empty() && p.controller == &c && p.generation == c.document_generation()
        && p.looks == c.looks_revision() && p.naming == ui::naming_generation() && p.side_edits == c.counters().side_edits) {
        p.revision = c.edit_revision();
        p.names = s.shown_revision();
        p.publishes = c.counters().publishes;
        g_dragged_actors.clear();
        read_pose(s, p);
        return p;
    }
    p = Picked{};
    p.controller = &c;
    p.generation = c.document_generation();
    p.revision = c.edit_revision();
    p.looks = c.looks_revision();
    p.naming = ui::naming_generation();
    p.names = s.shown_revision();
    p.publishes = c.counters().publishes;
    p.side_edits = c.counters().side_edits;
    p.selected_actors.assign(actors.begin(), actors.end());
    const std::optional<ActorId> lead = c.selection().primary();
    if (lead) p.actors.push_back(*lead);
    for (const ActorId id : actors)
        if (id != lead) p.actors.push_back(id);
    p.lights.assign(lights.rbegin(), lights.rend());
    read_objects(s, p);
    read_pose(s, p);
    return p;
}

bool any_locked(Shell& s, const Picked& p) {
    const ui::ActorVisibility& view = s.controller.visibility();
    if (view.locked.empty() && view.locked_lights.empty()) return false;
    return std::ranges::any_of(p.actors, [&](ActorId id) { return actor_locked(s, id); })
        || std::ranges::any_of(p.lights, [&](LightId id) { return view.locked_lights.contains(static_cast<u32>(id)); });
}

// ---- Small pieces

std::string why_not(const Status& status) {
    for (const Diagnostic& d : status.diagnostics())
        if (d.severity != Severity::Info) return d.message;
    return kNoReason;
}
void say_if_refused(Shell& s, const Status& status) {
    if (!status.ok()) message(s, why_not(status));
}
void submit(Shell& s, Result<persist::AuthoredCommand> made, const char* label) {
    if (!made.has_value()) return message(s, made.diagnostics().empty() ? kNoReason : made.diagnostics().front().message);
    say_if_refused(s, s.controller.submit_command(std::move(made.value()), label));
}

void dim(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::text(text));
    ImGui::PopStyleColor();
}

std::string number(double value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.2f", value == 0 ? 0.0 : value);
    return text;
}

// ---- The name line

void draw_icon(const char* icon) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), kit::text(icon));
    ImGui::SameLine();
}

// "Prop, one of 3. Select all 3"
void draw_kind_line(Shell& s, const Picked& p) {
    const std::size_t like = std::max(p.like_actors.size(), p.like_lights.size());
    const char*       kind = text_of(*p.kind).one;
    if (like < 2) return dim(kind);
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextUnformatted(kit::format("%s, one of %zu.", kind, like));
    ImGui::PopStyleColor();
    ImGui::SameLine();
    char link[48];
    std::snprintf(link, sizeof link, "Select all %zu###select_like", like);
    if (kit::TextLink(kit::label(link))) {
        const std::vector<ActorId> actors = p.like_actors;
        const std::vector<LightId> lights = p.like_lights;
        s.controller.select_box(actors, lights, ui::SelectMode::Replace);
        return;
    }
    item_tooltip("ux2.select_like");
}

void draw_one_name(Shell& s, const Picked& p, bool locked) {
    draw_icon(text_of(*p.kind).icon);
    if (details_requested("name")) ImGui::SetKeyboardFocusHere();
    kit::BeginDisabled(locked, "why.object.locked");
    std::string name = p.name;
    if (text_field(kit::label("##name"), name, kit::opt_text(p.name_hint.c_str()))) {
        const Status renamed = p.actors.empty() ? s.controller.rename_light(p.lights.front(), name) : s.controller.rename_actor(p.actors.front(), name);
        if (!renamed.ok()) refuse_field(why_not(renamed));
    }
    kit::EndDisabled();
}

// "6 objects", with a button per kind that keeps only those selected.
void draw_many_names(Shell& s, const Picked& p) {
    kit::PushFont(kit::Font::Title);
    if (p.kind) kit::TextUnformatted(kit::format("%zu %s", p.size(), text_of(*p.kind).many));
    else kit::TextUnformatted(kit::format("%zu objects", p.size()));
    kit::PopFont();
    if (p.kind) return;
    std::optional<Kind> keep;
    bool                first = true;
    for (std::size_t k = 0; k < p.counts.size(); ++k) {
        if (p.counts[k] == 0) continue;
        const KindText&   words = kKinds[k];
        std::string       one = words.one;
        one[0] = static_cast<char>(one[0] - 'A' + 'a');
        const std::string label = std::to_string(p.counts[k]) + " " + (p.counts[k] == 1 ? one : std::string(words.many));
        ImGui::PushID(static_cast<int>(k));
        if (!first) kit::SameLineIfFits(kit::ButtonWidth(label.c_str(), kit::Kind::Secondary, kit::Size::Sm));
        if (kit::Button(ui::shown_text(label.c_str()), kit::Kind::Secondary, kit::Size::Sm, "ux2.keep_kind")) keep = static_cast<Kind>(k);
        ImGui::PopID();
        first = false;
    }
    if (!keep) return;
    std::vector<ActorId> actors;
    for (const ActorId id : p.selected_actors)
        if (const model::Actor* actor = actor_of(s, id); actor != nullptr && kind_of(*actor) == *keep) actors.push_back(id);
    const std::vector<LightId> lights = *keep == Kind::Light ? p.lights : std::vector<LightId>{};
    s.controller.select_box(actors, lights, ui::SelectMode::Replace);
}

void draw_state_line(Shell& s, const Picked& p, bool locked) {
    const bool hidden = std::ranges::any_of(p.actors, [&](ActorId id) { return actor_hidden(s, id); });
    if (!hidden && !locked) return;
    const bool one = p.size() == 1;
    if (hidden) kit::Chip(one ? ui::UserText(ICON_LC_EYE_OFF " Hidden here") : ui::UserText(ICON_LC_EYE_OFF " Some are hidden here"), kit::Tone::Neutral);
    if (hidden && locked) ImGui::SameLine();
    if (locked) kit::Chip(one ? ui::UserText(ICON_LC_LOCK " Locked") : ui::UserText(ICON_LC_LOCK " Some are locked"), kit::Tone::Warn);
}

// ---- Position and size

void cancel_move() {
    if (g_move) g_move->cancel();
    g_move.reset();
}

// One row of three boxes. `write` gives an object its new pose from the one it had when the edit began.
template <class Write>
void pose_row(Shell& s, const ui::UserLabel& label, const std::array<std::optional<double>, 3>& shown, const std::array<NumberSpec, 3>& specs,
              Write&& write) {
    int              axis = 0;
    NumberEdit       edit;
    const bool       final = xyz_field(label, shown, specs, axis, edit);
    const FieldState state = field_state();
    if (state == FieldState::Cancelled) return cancel_move();
    if (!final && state != FieldState::Preview) return;
    if (!g_move) {
        g_move = std::make_unique<ui::MoveEdit>(s.controller);
        if (!g_move->begin()) return cancel_move();
    }
    g_move->change([&](const Trs& start) { return write(start, axis, edit); });
    if (!final) return;
    const Status moved = g_move->commit();
    g_move.reset();
    say_if_refused(s, moved);
}

float& axis_of(Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

void draw_size_line(Shell& s, const Picked& p) {
    if (!p.unscaled) {
        // A canvas keeps its size whatever its object's scale, and is first placed a frame after it is picked.
        const std::optional<Vec3> screen = p.size() == 1 && !p.actors.empty() ? screen_size(s, p.actors.front()) : std::nullopt;
        if (screen) dim((number(screen->x) + " x " + number(screen->y) + " m").c_str());
        return;
    }
    const Vec3& u = *p.unscaled;
    const auto  side = [&](int axis, float unscaled) { return std::abs(p.pose.scale[static_cast<std::size_t>(axis)].value_or(1.0)) * unscaled; };
    dim((number(side(0, u.x)) + " x " + number(side(1, u.y)) + " x " + number(side(2, u.z)) + " m").c_str());
}

bool would_loop(Shell& s, const Picked& p, ActorId parent) {
    for (std::optional<ActorId> up = parent; up;) {
        if (std::ranges::find(p.actors, *up) != p.actors.end()) return true;
        const model::Actor* actor = actor_of(s, *up);
        up = actor != nullptr ? actor->parent : std::nullopt;
    }
    return false;
}

void draw_moves_with(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), "Moves with");
    item_tooltip("ux2.moves_with");
    if (!p.moves_with) dim("They move with different objects. Pick one to set it for all.");
    const std::vector<ActorId> ids = p.actors;   // an edit reads the selection again
    inspector::draw_object_ref_row(s, lead, locked, p.moves_with.value_or(0), [&](u64 nodeid) {
        const model::Actor* parent = nodeid != 0 ? model::find_actor_by_nodeid(s.controller.document(), ActorNameHash{nodeid}) : nullptr;
        if (parent != nullptr && would_loop(s, p, parent->id)) return message(s, "It already moves with one of these.");
        say_if_refused(s, s.controller.reparent(ids, parent != nullptr ? parent->id : ActorId{}));
    });
}

std::string position_summary(const Picked& p) {
    const auto& at = p.pose.position;
    if (!at[0] && !at[1] && !at[2]) return "Mixed";
    std::string out;
    for (const std::optional<double>& axis : at) out += (out.empty() ? "" : ", ") + (axis ? number(*axis) : std::string("mixed"));
    return out;
}

void draw_position(Shell& s, const Picked& p, const model::Actor* lead, bool locked) {
    if (!begin_section("position", "Position and size", ui::shown_text(position_summary(p).c_str()), true)) return;
    kit::BeginDisabled(locked, "why.object.locked");
    constexpr NumberSpec kPlace{};
    constexpr NumberSpec kAngle{.unit = "\xC2\xB0", .decimals = 0};
    const auto           same = [](const NumberSpec& spec) { return std::array{spec, spec, spec}; };
    pose_row(s, kit::label("Position"), p.pose.position, same(kPlace), [](Trs at, int axis, const NumberEdit& edit) {
        float& v = axis_of(at.pos, axis);
        v = static_cast<float>(edit.on(v));
        return at;
    });
    static std::vector<TypedAngles> typed;
    typed.clear();
    pose_row(s, kit::label("Rotation"), p.pose.rotation, same(kAngle), [](Trs at, int axis, const NumberEdit& edit) {
        Vec3   angles = angles_of(at.rot);
        float& v = axis_of(angles, axis);
        v = static_cast<float>(edit.on(v));
        at.rot = ui::quat_from_euler_degrees(angles);
        if (typed.size() < kMostTypedAngles && std::ranges::none_of(typed, [&](const TypedAngles& t) { return same_turn(t.made, at.rot); }))
            typed.push_back({at.rot, angles});
        return at;
    });
    if (!typed.empty() && !g_move) g_typed_angles = std::move(typed);   // committed
    if (p.pose.has_scale) {
        std::array<NumberSpec, 3> sides = same(kPlace);
        if (p.unscaled) {
            sides[0].metres_per_unit = p.unscaled->x;
            sides[1].metres_per_unit = p.unscaled->y;
            sides[2].metres_per_unit = p.unscaled->z;
        }
        pose_row(s, kit::label("Scale"), p.pose.scale, sides, [](Trs at, int axis, const NumberEdit& edit) {
            float& v = axis_of(at.scale, axis);
            v = static_cast<float>(edit.on(v));
            return at;
        });
        draw_size_line(s, p);
    }
    kit::EndDisabled();
    if (lead != nullptr && p.lights.empty()) {
        draw_moves_with(s, p, *lead, locked);
        if (p.size() == 1 && inspector::has_part(s, *lead, locked, "Volume shape")) {
            kit::SubHeading("Shape");
            inspector::draw_part(s, *lead, locked, "Volume shape");
        }
    }
    end_section();
}

// ---- Behaviour

// The parts a behaviour needs come with it, as Add behaviour adds them.
void give_to_all(Shell& s, const Picked& p, const Behaviour& behaviour) {
    refresh_stock_census(s);
    std::vector<ui::EditorController::ComponentAdd> adds;
    for (const ActorId id : p.actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr || std::ranges::find(actor->components, behaviour.system, &model::ComponentInstance::system) != actor->components.end()) continue;
        if (const Status checks = kind_refusals(*actor, behaviour.system); !checks.ok()) return message(s, why_not(checks));
        adds.push_back({id, behaviour.system});
        model::Actor with = *actor;
        with.components.emplace_back().system = behaviour.system;
        for (const CsNameHash need : missing_required(with, behaviour.system)) adds.push_back({id, need});
    }
    say_if_refused(s, s.controller.add_components(adds, "Give all " + behaviour.name));
}

void draw_shared_behaviours(Shell& s, const Picked& p, bool locked) {
    const Behaviour* chosen = nullptr;
    for (const Behaviour& behaviour : p.behaviours) {
        if (behaviour.count == p.actors.size()) continue;
        ImGui::PushID(static_cast<int>(&behaviour - p.behaviours.data()));   // the list is copied every frame, so no address
        ImGui::AlignTextToFramePadding();
        kit::TextUnformatted(kit::format("%s, %zu of %zu", behaviour.name.c_str(), behaviour.count, p.actors.size()));
        ImGui::SameLine();
        if (kit::Button("Give to all", kit::Kind::Secondary, kit::Size::Sm, "ux2.give_to_all", ui::shown_text(locked ? "Some of these are locked." : nullptr)))
            chosen = &behaviour;
        ImGui::PopID();
    }
    if (chosen == nullptr) return;
    const Behaviour behaviour = *chosen;   // the edits below rebuild the list
    give_to_all(s, Picked(p), behaviour);
}

void draw_touch_switches(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    kit::BeginDisabled(locked, "why.object.locked");
    const inspector::SolidState solid = inspector::solid_state(s, lead);
    if (solid.objects > 0) {
        using enum codecs::CollisionPreset;
        // The first five are the common ones; the box sets the rest apart. More has a switch for each group.
        constexpr codecs::CollisionPreset kStops[] = {BlockAll, TeamedPlayersOnly, DiscOnly, PlayersPass, None, BlueTeamPasses, OrangeTeamPasses, ShotsOnly, OverlapGrabbable, Custom};
        constexpr ui::UserText kNames[] = {"Everything", "Only players", "Only the disc", "Everything but players", "Nothing",
                                           "All but the blue team", "All but the orange team", "Only shots", "Nothing, but hands can hold it", "Its own setting"};
        constexpr std::size_t  kCommon = 5, kPickable = std::size(kStops) - 1;
        const std::vector<ActorId> ids(solid.ids.begin(), solid.ids.end());
        const bool                 same = std::ranges::all_of(solid.stops, [&](auto stops) { return stops == solid.stops.front(); });
        const bool                 own = std::ranges::find(solid.stops, Custom) != solid.stops.end();
        const auto                 at = static_cast<int>(std::ranges::find(kStops, solid.stops.front()) - std::begin(kStops));
        int                        picked = 0;
        // "Its own setting" can't be picked, only kept: it is listed while an object has one.
        if (choice_field(kit::label("What it stops"), std::span(kNames).first(own ? kPickable + 1 : kPickable), same ? std::optional(at) : std::nullopt, picked, kCommon) && kStops[picked] != Custom) {
            std::vector<ActorId> changed;
            for (std::size_t i = 0; i < ids.size(); ++i) {
                if (solid.stops[i] != kStops[picked]) changed.push_back(ids[i]);
            }
            if (!changed.empty()) say_if_refused(s, s.controller.set_collision(changed, kStops[picked]));
        }
        item_tooltip("ux2.solid");
        bool now = false;
        if (switch_field(kit::label("Players can climb it"), solid.climb, now)) say_if_refused(s, s.controller.set_surface_grabbable(ids, now));
        item_tooltip("ux2.climb");
    }
    if (p.all_bodies || solid.objects > 0) {
        const std::vector<ActorId> ids = p.actors;   // an edit reads the selection again
        const bool                 held = p.can_pick_up != std::optional(false);
        kit::BeginDisabled(!p.fixed.empty(), "why.object.fixed");
        bool now = false;
        if (switch_field(kit::label("Players can pick it up"), p.can_pick_up, now)) say_if_refused(s, s.controller.set_grabbable(ids, now));
        item_tooltip("ux2.pick_up");
        kit::BeginDisabled(held && p.fixed.empty(), "why.object.held");
        if (switch_field(kit::label("Moves when hit"), p.moves_when_hit, now)) say_if_refused(s, s.controller.set_moves_when_hit(ids, now));
        item_tooltip("ux2.moves_when_hit");
        kit::EndDisabled();
        kit::EndDisabled();
    }
    kit::EndDisabled();
}

void draw_behaviour(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    if (!begin_section("behaviour", "Behaviour", nullptr, true)) return;
    const bool one = p.size() == 1;
    draw_touch_switches(s, p, lead, locked);
    inspector::draw_card_messages();
    inspector::draw_cards(s, lead, locked, [](const inspector::CardInfo& card) { return one_of(card.type, kBehaviourTypes); }, false);
    if (one) {
        for (const char* part : {"Launch tube", "Forward spawn", "Movement"}) {
            if (!inspector::has_part(s, lead, locked, part)) continue;
            kit::SubHeading(ui::shown_text(part));
            inspector::draw_part(s, lead, locked, part);
        }
        if (inspector::has_cosmetic_display()) inspector::draw_cosmetic_display(s, lead);
        inspector::draw_lights_on(s, lead);
        inspector::draw_add_component(s, lead, locked, ICON_LC_PLUS "  Add behaviour");
    } else {
        draw_shared_behaviours(s, p, locked);
    }
    end_section();
}

// ---- Model, Detail and Quest

std::string plain_model_name(Shell& s, u64 asset) {
    std::string name = ui::plain_stored_name(ui::display_symbol(s.session().names(), &s.controller.document(), asset), s.session().names());
    return name.starts_with("unnamed ") ? "Model " + name.substr(name.find_last_of("# ") + 1) : name;
}

void draw_model(Shell& s, const model::Actor& lead, bool locked) {
    const auto is_model = [](const inspector::CardInfo& card) { return one_of(card.type, kModelTypes); };
    const bool blockout = inspector::has_part(s, lead, locked, "Blockout");
    if (!blockout && !inspector::has_cards(s, lead, locked, is_model)) return;
    const u64         asset = ui::actor_model_asset(lead);
    const std::string summary = asset != 0 ? plain_model_name(s, asset) : std::string();
    if (!begin_section("model", "Model", ui::shown_text(summary.c_str()))) return;
    if (blockout) inspector::draw_part(s, lead, locked, "Blockout");
    else inspector::draw_card_rows(s, lead, locked, is_model);
    const char* const why = locked ? "This object is locked." : cut_faces_unavailable(s);
    if (kit::Button(ICON_LC_SCISSORS "  Cut faces", kit::Kind::Secondary, kit::Size::Sm, "ux2.cut_faces", ui::shown_text(why != nullptr && *why != 0 ? why : nullptr)))
        cut_faces(s);
    draw_export_mesh_controls(s);
    end_section();
}

std::string quest_summary(const Picked& p) {
    if (!p.on_quest) return "Mixed";
    if (!*p.on_quest) return "Not on Quest";
    return p.separate == false && p.quest_detail == std::int8_t{0} && p.quest_model == u64{0} ? "Automatic" : "Set by you";
}

// Every selected object's Quest choices of one kind replaced, as one undo step. An empty `next` takes the choice away.
void set_quest_choice(Shell& s, std::span<const ActorId> actors, QuestKind kind, const std::optional<model::QuestActorOverride>& next, const char* label) {
    model::QuestOverrides layer = s.controller.document().quest_overrides;
    for (const ActorId id : actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr) continue;
        std::vector<model::QuestActorOverride> mine;
        for (const model::QuestActorOverride& o : layer.actors)
            if (o.actor == actor->nodeid && o.kind != kind) mine.push_back(o);
        if (next) mine.push_back(*next);
        layer = persist::with_actor_overrides(std::move(layer), actor->nodeid, std::move(mine));
    }
    submit(s, persist::author_set_quest_overrides(s.controller.document(), std::move(layer), label), label);
}

std::vector<ChooseRow> models_in_map(Shell& s, bool static_only) {
    std::vector<ChooseRow>  rows;
    std::unordered_set<u64> seen;
    for (const model::Actor& actor : s.controller.document().actors) {
        const u64 asset = static_only ? importers::static_model_of(actor).value_or(0) : ui::actor_model_asset(actor);
        if (asset != 0 && seen.insert(asset).second)
            rows.push_back({asset, plain_model_name(s, asset), ui::display_symbol(s.session().names(), &s.controller.document(), asset), ICON_LC_BOX});
    }
    std::ranges::sort(rows, {}, &ChooseRow::name);
    return rows;
}

void swap_models(Shell& s, std::span<const ActorId> actors, u64 asset) {
    const std::string label = "Change the model of " + std::to_string(actors.size()) + " objects";
    ui::BatchScope    step(s.controller, label, false);
    std::size_t       refused = 0;
    std::string       why;
    for (const ActorId id : actors) {
        const model::Actor* actor = actor_of(s, id);
        if (actor == nullptr || importers::static_model_of(*actor) == asset) continue;
        const auto part = std::ranges::find_if(actor->components, [](const model::ComponentInstance& c) { return type_of(c) == "CStaticInstanceModelCR"; });
        if (part == actor->components.end()) continue;
        const Status swapped = s.controller.swap_static_model(id, part->instance_name, asset, label);
        if (swapped.ok()) continue;
        if (++refused == 1) why = why_not(swapped);
    }
    step.commit();
    if (refused > 0) message(s, std::to_string(refused) + (refused == 1 ? " object kept its model. " : " objects kept their model. ") + why);
}

// One object gets the full list of draw_model; several get the models this map already has.
void draw_shared_model(Shell& s, const Picked& p, bool locked) {
    const std::string summary = p.model ? plain_model_name(s, *p.model) : std::string("Mixed");
    if (!begin_section("model", "Model", ui::shown_text(summary))) return;
    if (kit::Button("Change the model of all of them...", kit::Kind::Secondary, kit::Size::Sm, "ux2.swap_models", ui::shown_text(locked ? "Some of these are locked." : nullptr))) {
        ChooseSpec spec{.title = "Pick the model they all get", .empty = "This map has no other models yet.", .rows = models_in_map(s, true)};
        spec.on_pick = [actors = p.actors](Shell& shell, u64 asset) { swap_models(shell, actors, asset); };
        choose(s, std::move(spec));
    }
    end_section();
}

// The models the map already draws: the ones the headset version is sure to have.
void choose_quest_model(Shell& s, std::vector<ActorId> actors) {
    ChooseSpec spec{.title = "Pick the model Quest draws instead", .empty = "This map has no other models yet.", .rows = models_in_map(s, false)};
    spec.on_pick = [actors = std::move(actors)](Shell& shell, u64 asset) {
        set_quest_choice(shell, actors, QuestKind::ReplaceAsset, model::QuestActorOverride{{}, QuestKind::ReplaceAsset, asset, 0}, "Another model on Quest");
    };
    choose(s, std::move(spec));
}

const char* why_no_quest_model(Shell& s, std::span<const ActorId> actors) {
    for (const ActorId id : actors)
        if (const model::Actor* actor = actor_of(s, id); actor != nullptr)
            if (const char* why = ui::why_no_quest_model(*actor)) return why;
    return nullptr;
}

void draw_quest_choices(Shell& s, const Picked& p) {
    const std::vector<ActorId> actors = p.actors;   // an edit reads the selection again
    const Picked               was = p;
    bool                       now = false;
    if (switch_field(kit::label("Show on Quest"), was.on_quest, now))
        set_quest_choice(s, actors, QuestKind::Hide, now ? std::nullopt : std::optional(model::QuestActorOverride{{}, QuestKind::Hide, 0, 0}),
                         now ? "Show on Quest" : "Hide on Quest");
    item_tooltip("ux2.quest_show");
    if (was.on_quest == false) return;

    if (switch_field(kit::label("Keep separate on Quest"), was.separate, now)) {
        std::vector<ActorNameHash> objects;
        for (const ActorId id : actors)
            if (const model::Actor* actor = actor_of(s, id)) objects.push_back(actor->nodeid);
        say_if_refused(s, ui::set_keep_separate(s.controller, objects, now));
    }
    item_tooltip("ux2.quest_separate");

    const ui::UserText kDetail[] = {"Same as on PC", "Simpler", "Simplest"};
    int                detail = 0;
    if (choice_field(kit::label("Detail on Quest"), kDetail, was.quest_detail ? std::optional<int>(-*was.quest_detail) : std::nullopt, detail)) {
        const auto bias = static_cast<std::int8_t>(-detail);
        set_quest_choice(s, actors, QuestKind::LodBias, bias == 0 ? std::nullopt : std::optional(model::QuestActorOverride{{}, QuestKind::LodBias, 0, bias}),
                         "Detail on Quest");
    }
    item_tooltip("ux2.quest_detail");

    const bool replaced = !was.quest_model || *was.quest_model != 0;
    if (replaced) {
        dim(was.quest_model ? ("Quest draws " + plain_model_name(s, *was.quest_model)).c_str()
                            : "Quest draws other models for some of these.");
    }
    if (kit::Button("Use another model on Quest...", kit::Kind::Secondary, kit::Size::Sm, "ux2.quest_model", ui::shown_text(why_no_quest_model(s, actors))))
        choose_quest_model(s, actors);
    if (!replaced) return;
    kit::SameLineIfFits(kit::ButtonWidth("Use its own model", kit::Kind::Tertiary, kit::Size::Sm));
    if (kit::Button("Use its own model", kit::Kind::Tertiary, kit::Size::Sm)) set_quest_choice(s, actors, QuestKind::ReplaceAsset, std::nullopt, "Its own model on Quest");
}

void draw_detail_and_quest(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    if (!begin_section("quest", "Detail and Quest", ui::shown_text(quest_summary(p).c_str()))) return;
    if (p.all_static && p.model) {
        kit::SubHeading("Levels of detail");
        inspector::draw_part(s, lead, locked, "Detail levels");
    } else if (p.all_static) {
        dim("These use different models. Select copies of one model to change its levels of detail.");
    }
    kit::SubHeading("Quest");
    draw_object_quest(s, lead.id);
    end_section();
}

// ---- Advanced

void draw_object_advanced(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    const bool behaviours_above = p.kind && has_behaviour_section(*p.kind);
    if (!begin_section("advanced", "Advanced", behaviours_above ? ui::UserText("Weight, friction, hit sound") : ui::UserText(nullptr))) return;
    const bool one = p.size() == 1;
    if (p.kind && !behaviours_above) {
        draw_touch_switches(s, p, lead, locked);
        inspector::draw_card_messages();
        inspector::draw_cards(
            s, lead, locked, [&](const inspector::CardInfo& card) { return one_of(card.type, kBehaviourTypes) && !own_card(*p.kind, card.type); }, false);
        if (one) inspector::draw_add_component(s, lead, locked, ICON_LC_PLUS "  Add behaviour");
    }
    if (p.all_bodies) {
        kit::SubHeading("Weight and friction");
        inspector::draw_physics_body(s, lead, locked, true);
    }
    kit::SubHeading("Collision");
    inspector::draw_collision_body(s, lead, locked, true);
    inspector::draw_cards(s, lead, locked, [](const inspector::CardInfo& card) { return one_of(card.type, kPhysicsTypes); }, false);

    // The rule plans the whole map's visibility after each edit, so it runs only while the user has it open.
    if (kit::TreeNode(kit::label("When it is drawn"))) {
        draw_visibility_rule_section(s, lead, locked);
        ImGui::TreePop();
    }
    if (one) {
        std::string name = ui::engine_name(lead, s.session().names());
        if (name.empty() && s.selected < s.outline.size()) name = s.outline[s.selected].game_name;
        if (!name.empty()) dim(("The game's name: " + name).c_str());
        if (kit::TreeNode(kit::label("Lighting"))) {
            inspector::draw_lighting_notes(s, lead, locked);
            ImGui::TreePop();
        }
        if (inspector::has_part(s, lead, locked, "What this object needs") && kit::TreeNode(kit::label("What it needs to work"))) {
            inspector::draw_part(s, lead, locked, "What this object needs");
            ImGui::TreePop();
        }
        if (kit::TreeNode(kit::label("Parts of the game's own"))) {
            inspector::draw_cards(
                s, lead, locked,
                [](const inspector::CardInfo& card) {
                    return !one_of(card.type, kBehaviourTypes) && !one_of(card.type, kModelTypes) && !one_of(card.type, kPhysicsTypes)
                        && !one_of(card.type, kScreenTypes) && card.type != "CScriptCR";
                },
                false);
            ImGui::TreePop();
        }
        if (kit::TreeNode(kit::label("Every stored value"))) {
            inspector::draw_stored_values(s, lead, locked);
            ImGui::TreePop();
        }
    }
    end_section();
}

// ---- The kinds

struct OwnSection {
    const char* id;
    const char* title;
};
std::optional<OwnSection> own_section(Kind kind) {
    switch (kind) {
    case Kind::Goal: return OwnSection{"goal", "Goal"};
    case Kind::Spawn: return OwnSection{"team", "Team"};
    case Kind::Screen: return OwnSection{"screen", "Screen"};
    case Kind::Zone: return OwnSection{"zone", "Zone"};
    case Kind::Sound: return OwnSection{"sound", "Sound"};
    case Kind::Effect: return OwnSection{"effect", "Effect"};
    default: return std::nullopt;
    }
}

// The settings that make it this kind of thing, without a card around them.
void draw_own_section(Shell& s, const Picked& p, const model::Actor& lead, bool locked) {
    const std::optional<OwnSection> own = own_section(*p.kind);
    if (!own) return;
    const auto mine = [&](const inspector::CardInfo& card) { return own_card(*p.kind, card.type); };
    const bool forward = p.size() == 1 && inspector::has_part(s, lead, locked, "Forward spawn");
    const bool trigger = p.size() == 1 && ui::zones::is_trigger_zone(lead);
    if (!forward && !trigger && !inspector::has_cards(s, lead, locked, mine)) return;
    if (!begin_section(own->id, ui::shown_text(own->title), nullptr, *p.kind != Kind::Screen)) return;
    if (trigger) {
        const bool has_settings = inspector::has_cards(s, lead, locked, mine);
        draw_zone_actions(s, lead, locked);
        if (has_settings && kit::TreeNode(kit::label("The signals it sends"))) {
            inspector::draw_card_rows(s, lead, locked, mine);
            ImGui::TreePop();
        }
        end_section();
        return;
    }
    inspector::draw_card_rows(s, lead, locked, mine);
    if (forward) inspector::draw_part(s, lead, locked, "Forward spawn");
    if (p.kind == Kind::Effect && p.size() == 1) {
        kit::BeginDisabled(locked, "why.object.locked");
        draw_effect_copy(s, p.actors.front());
        kit::EndDisabled();
    }
    end_section();
}

// What only made it the kind it was: the old kind's own parts and what those require, unless the new kind or anything
// that stays needs them. A script stays, since it is the user's work.
std::vector<CsNameHash> parts_of_old_kind(const model::Actor& actor, CsNameHash next) {
    const auto required = [](CsNameHash system) {
        const ObjectKind* kind = requirements_for(system);
        return kind != nullptr ? std::span<const ComponentNeed>(kind->required) : std::span<const ComponentNeed>();
    };
    const auto lists = [](std::span<const ComponentNeed> needs, CsNameHash system) { return std::ranges::find(needs, system, &ComponentNeed::system) != needs.end(); };
    const ObjectKind*       wanted = requirements_for(next);
    std::vector<CsNameHash> old_kinds, going, staying;
    if (wanted == nullptr) return going;
    for (const model::ComponentInstance& c : actor.components)
        if (c.system != next && (type_of(c) == "CEventCR" || one_of(type_of(c), kZoneTypes))) old_kinds.push_back(c.system);
    for (const model::ComponentInstance& c : actor.components) {
        const bool of_old = std::ranges::any_of(old_kinds, [&](CsNameHash old) { return old == c.system || lists(required(old), c.system); });
        const bool of_new = c.system == next || lists(wanted->required, c.system) || lists(wanted->typical, c.system);
        const bool script = type_of(c).find("Script") != std::string_view::npos;
        std::vector<CsNameHash>& side = of_old && !of_new && !script ? going : staying;
        if (std::ranges::find(side, c.system) == side.end()) side.push_back(c.system);
    }
    for (std::size_t i = 0; i < staying.size(); ++i) {
        for (const ComponentNeed& need : required(staying[i])) {
            if (std::erase(going, need.system) != 0) staying.push_back(need.system);
        }
    }
    return going;
}

Status change_kind(Shell& s, ActorId id, CsNameHash kind) {
    const model::Actor* actor = actor_of(s, id);
    if (actor == nullptr) return {};
    const std::vector<CsNameHash> going = parts_of_old_kind(*actor, kind);
    ui::BatchScope                step(s.controller, "Change kind", false);
    const Status                  made = make_object_a(s, id, kind);
    if (!made.ok()) return made;
    for (const CsNameHash part : going) {
        for (;;) {   // an object may hold two of one part
            const model::Actor* now = actor_of(s, id);
            if (now == nullptr) break;
            const auto at = std::ranges::find(now->components, part, &model::ComponentInstance::system);
            if (at == now->components.end()) break;
            const bool   made_it_old = one_of(type_of(*at), kZoneTypes);
            const Status removed = s.controller.remove_component(id, static_cast<int>(at - now->components.begin()), "Change kind");
            if (!removed.ok() && made_it_old) return removed;   // both kinds at once is what this must not leave
            if (!removed.ok()) break;
        }
    }
    step.commit();
    return made;
}

void draw_change_kind(Shell& s, const model::Actor& lead, bool locked) {
    if (kit::Button(ICON_LC_REPLACE "  Change kind", kit::Kind::Secondary, kit::Size::Sm, "ux2.change_kind", ui::shown_text(locked ? "This object is locked." : nullptr))) {
        refresh_stock_census(s);
        ChooseSpec spec{.title = "What should this zone be?", .empty = "There is nothing else it can be."};
        for (std::size_t i = 0; i < object_kinds().size(); ++i) {
            const ObjectKind& kind = object_kinds()[i];
            if (kind.curated && kind_refusals(lead, kind.system).ok()) spec.rows.push_back({i, kind.name, kind.description, ICON_LC_SQUARE_DASHED});
        }
        spec.on_pick = [id = lead.id](Shell& shell, u64 at) {
            if (at < object_kinds().size()) say_if_refused(shell, change_kind(shell, id, object_kinds()[static_cast<std::size_t>(at)].system));
        };
        choose(s, std::move(spec));
    }
}

void draw_screen(Shell& s, const model::Actor& lead) {
    if (!begin_section("screen_text", "Text on this screen", nullptr, true)) return;
    draw_screen_texts(s, lead.id);
    end_section();
}

void draw_script(Shell& s, const Picked& p, bool locked) {
    if (!begin_section("script", "Script", nullptr, true)) return;
    draw_object_scripts(s, p.actors, locked);
    if (p.kind == Kind::Zone) dim("Who sets it off, and when, is part of the script.");
    end_section();
}

void draw_warnings(Shell& s, const Picked& p, const model::Actor& lead) {
    if (p.size() != 1) return;
    draw_missing_component_warning(s, lead);
}

// What a kiosk placed from the Library does in this map.
void draw_kiosk_note(Shell& s, const model::Actor& lead) {
    const std::optional<persistence::MintedName> minted = persistence::parse_minted(lead.name);
    if (!minted || minted->kit.stock != persistence::KitKey::Stock::Kiosk) return;
    const auto& kiosks = library_kiosks(s);
    const auto  found = std::ranges::find_if(kiosks, [&](const persist::LibraryKiosk& k) { return k.kiosk.actor == minted->kit.actor; });
    if (found != kiosks.end()) dim(found->note.c_str());
}

void draw_object_data_button(Shell& s) {
    ImGui::Spacing();
    if (kit::Button(ICON_LC_DATABASE "  Object data...", kit::Kind::Secondary, kit::Size::Sm, "details.object_data")) open_tool(s, "object_data");
}

void draw_objects(Shell& s, const Picked& p, bool locked) {
    // The bodies follow the Shell's own idea of the picked object, which lags a frame behind a delete.
    const auto& actors = s.session().document().actors;
    if (s.selected >= actors.size() || s.selected >= s.outline.size() || actors[s.selected].id != p.actors.front()) return;
    const model::Actor& lead = actors[s.selected];
    inspector::sync(s, lead);

    const bool one = p.size() == 1;
    if (one && p.kind == Kind::Zone) draw_change_kind(s, lead, locked);
    draw_warnings(s, p, lead);
    if (one) draw_kiosk_note(s, lead);
    draw_position(s, p, &lead, locked);
    if (!p.lights.empty()) return;   // lights and objects share only where they are

    const DetailsTarget target{.actors = p.actors, .lights = p.lights, .locked = locked};
    if (p.kind) {
        if (one && p.kind == Kind::Screen) draw_screen(s, lead);
        if (p.kind == Kind::Zone && (one || p.all_scripted)) draw_script(s, p, locked);
        draw_own_section(s, p, lead, locked);
    }
    if (details_have_look(s, target)
        && begin_section("look", "Look", ui::shown_text(details_look_summary(s, target).c_str()), true)) {
        draw_details_look(s, target);
        end_section();
    }
    if (p.kind && has_behaviour_section(*p.kind)) draw_behaviour(s, p, lead, locked);
    if (p.kind != Kind::Zone && p.all_scripted) draw_script(s, p, locked);
    if (one) draw_model(s, lead, locked);
    else if (p.all_static) draw_shared_model(s, p, locked);
    if (p.kind == Kind::Prop || p.all_static) draw_detail_and_quest(s, p, lead, locked);
    draw_object_advanced(s, p, lead, locked);
    draw_object_data_button(s);
}

void draw_lights(Shell& s, const Picked& p, bool locked) {
    const DetailsTarget target{.actors = p.actors, .lights = p.lights, .locked = locked};
    draw_position(s, p, nullptr, locked);
    if (begin_section("light", "Light", ui::shown_text(details_light_summary(s, target).c_str()), true)) {
        draw_details_light(s, target);
        end_section();
    }
    if (begin_section("advanced", "Advanced")) {
        draw_details_light_advanced(s, target);
        end_section();
    }
    draw_object_data_button(s);
}

// ---- A visibility zone

const std::vector<ui::VisZoneRow>& zone_rows(Shell& s) {
    static std::vector<ui::VisZoneRow> rows;
    static u64                         generation = ~u64{0}, revision = 0;
    const ui::EditorController&        c = s.controller;
    if (generation != c.document_generation() || revision != c.edit_revision()) {
        ui::VisZoneGeometry& geometry = ui::vis_zone_geometry();
        geometry.refresh(c.document(), c.document_generation());
        rows = ui::vis_zone_rows(c.document(), geometry.zones());
        generation = c.document_generation();
        revision = c.edit_revision();
    }
    return rows;
}

void draw_zone_position(Shell& s, const ui::VisZoneRow& zone) {
    const std::string at = number(zone.box.pos.x) + ", " + number(zone.box.pos.y) + ", " + number(zone.box.pos.z);
    if (!begin_section("position", "Position and size", ui::shown_text(at.c_str()), true)) return;
    const auto axes = [](const Vec3& v, double by) { return std::array<std::optional<double>, 3>{v.x * by, v.y * by, v.z * by}; };
    int        axis = 0;
    NumberEdit edit;
    Obb        next = zone.box;
    bool       changed = false;
    if (xyz_field(kit::label("Position"), axes(zone.box.pos, 1), NumberSpec{}, axis, edit)) {
        float& v = axis_of(next.pos, axis);
        v = static_cast<float>(edit.on(v));
        changed = true;
    }
    const Vec3 angles = angles_of(zone.box.rot);
    if (xyz_field(kit::label("Rotation"), axes(angles, 1), NumberSpec{.unit = "\xC2\xB0", .decimals = 0}, axis, edit)) {
        Vec3   turned = angles;
        float& v = axis_of(turned, axis);
        v = static_cast<float>(edit.on(v));
        next.rot = ui::quat_from_euler_degrees(turned);
        g_typed_angles.assign(1, {next.rot, turned});
        changed = true;
    }
    if (xyz_field(kit::label("Size"), axes(zone.box.half, 2), NumberSpec{.min = 0.1, .max = 100000, .unit = "m"}, axis, edit)) {
        float& v = axis_of(next.half, axis);
        v = static_cast<float>(edit.on(v * 2.0) / 2.0);
        changed = true;
    }
    if (changed) submit(s, ui::author_vis_zone_box(s.controller.document(), zone.id, next, "Change visibility zone"), "Change visibility zone");
    end_section();
}

void draw_areas(Shell& s, const ui::VisZoneRow& zone, std::span<const ui::VisZoneRow> zones) {
    if (!begin_section("areas", "Areas", nullptr, true)) return;
    dim("Untick an area to hide it from players who are in this zone. Only still objects that are wholly inside it are hidden.");
    const std::shared_ptr<const VisRelations> relations = ui::vis_relations_of(s.controller);
    if (relations->pending) {
        dim("Working out what this zone sees...");
        end_section();
        return;
    }
    if (!relations->why.empty()) dim(("Nothing is hidden for now: " + relations->why).c_str());
    const std::vector<ui::VisSeesRow> rows = ui::vis_sees_rows(s.controller.document(), *relations, zone.id, zones);
    if (rows.empty()) dim("This is the only zone. Place another one from Library > Gameplay > Visibility zone.");
    bool any_set = false;
    int  at = 0;
    for (const ui::VisSeesRow& row : rows) {
        const auto  to = std::ranges::find(zones, row.to, &ui::VisZoneRow::id);
        const char* name = to != zones.end() ? to->name.c_str() : "A zone without a name";
        any_set |= row.source == VisSeesSource::Override;
        ImGui::PushID(at++);
        bool sees = row.sees;
        if (kit::Checkbox(kit::label((std::string(name) + "###sees").c_str()), &sees))
            submit(s, ui::author_vis_sees(s.controller.document(), zone.id, row.to, sees ? model::VisSees::See : model::VisSees::Hide), sees ? "Show an area" : "Hide an area");
        ImGui::SameLine();
        kit::TextDisabled(kit::format("(%s)", std::string(ui::vis_sees_reason(row.source)).c_str()));
        ImGui::PopID();
    }
    if (any_set && kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm, "ux2.areas_reset"))
        submit(s, ui::author_vis_zone_reset(s.controller.document(), zone.id), "Reset areas");
    if (ui::vis_relations_updating(s.controller)) dim("Updating what each zone sees...");
    end_section();
}

void draw_zone_advanced(Shell& s, const ui::VisZoneRow& zone) {
    if (!begin_section("advanced", "Advanced")) return;
    std::vector<model::VisZoneMode> modes;
    std::vector<ui::UserText>       words;
    std::optional<int>              shown;
    for (const model::VisZoneMode mode : {model::VisZoneMode::Baked, model::VisZoneMode::Rules, model::VisZoneMode::AllVisible}) {
        if (mode == model::VisZoneMode::Baked && !zone.stock) continue;
        if (mode == zone.mode) shown = static_cast<int>(modes.size());
        modes.push_back(mode);
        words.push_back(ui::shown_text(ui::vis_mode_label(mode)));
    }
    int now = 0;
    if (choice_field(kit::label("What it hides"), words, shown, now)) {
        const model::VisZoneId ids[] = {zone.id};
        submit(s, ui::author_vis_zone_mode(s.controller.document(), ids, modes[static_cast<std::size_t>(now)], "What a zone hides"), "What a zone hides");
    }
    item_tooltip("ux2.zone_mode");

    std::vector<ActorNameHash> tied;
    for (const model::VisObjectRule& rule : s.controller.document().vis_rules)
        if (std::ranges::find(rule.zones, zone.id) != rule.zones.end()) tied.push_back(rule.actor);
    if (tied.empty()) dim("No object is tied to this zone.");
    else if (kit::Button(ui::shown_text((tied.size() == 1 ? "Select the object tied to it" : "Select the " + std::to_string(tied.size()) + " objects tied to it").c_str()),
                         kit::Kind::Secondary, kit::Size::Sm)) {
        std::vector<ActorId> ids;
        for (const ActorNameHash nodeid : tied)
            if (const model::Actor* actor = model::find_actor_by_nodeid(s.controller.document(), nodeid)) ids.push_back(actor->id);
        s.controller.select(ids, ui::SelectMode::Replace);
    }
    end_section();
}

void draw_vis_zone(Shell& s, model::VisZoneId id) {
    const std::vector<ui::VisZoneRow> zones = zone_rows(s);   // a copy: an edit below reads them again
    const auto                        zone = std::ranges::find(zones, id, &ui::VisZoneRow::id);
    if (zone == zones.end()) return dim("This zone is no longer in the map.");
    draw_icon(ICON_LC_SCAN_EYE);
    if (details_requested("name")) ImGui::SetKeyboardFocusHere();
    std::string name = zone->name;
    if (text_field(kit::label("##name"), name, "Visibility zone"))
        submit(s, ui::author_vis_zone_name(s.controller.document(), id, name), "Rename visibility zone");
    dim("Visibility zone");
    draw_zone_position(s, *zone);
    draw_areas(s, *zone, zones);
    draw_zone_advanced(s, *zone);
    ImGui::Spacing();
    if (kit::Button(ICON_LC_TRASH_2 "  Delete zone", kit::Kind::Danger, kit::Size::Sm, "ux2.zone_delete")) say_if_refused(s, ui::delete_selected_vis_zone(s.controller));
}

// ---- Things that are neither objects nor lights

struct Heading {
    const char* icon;
    const char* title;
    void (*body)(Shell&);
};

std::optional<Heading> scene_object_heading(Shell& s) {
    using Type = ui::SceneObjectRef::Type;
    if (selected_probe(s)) return Heading{ICON_LC_APERTURE, "Reflection point", draw_probe_card};
    if (selected_volumetric_light(s)) return Heading{ICON_LC_SUN, "Light beam", draw_volumetric_light_card};
    if (selected_collision(s)) return Heading{ICON_LC_BRICK_WALL, "Solid shape", draw_collision_card};
    const std::optional<ui::SceneObjectRef> object = s.controller.scene_object();
    if (!object) return std::nullopt;
    if (object->type == Type::StaticStrip) return Heading{ICON_LC_PUZZLE, "Part of an object", inspector::draw_object_piece};
    if (object->type == Type::BackdropDraw) return Heading{ICON_LC_MOUNTAIN, "Backdrop piece", inspector::draw_backdrop};
    if (object->type == Type::ShapeGroup) return Heading{ICON_LC_SHAPES, "Shape group", inspector::draw_shape_group};
    return Heading{ICON_LC_BOX, "Part of the original level", [](Shell&) { dim("It can't be changed here."); }};
}

void draw_details_part(Shell& s) {
    if (!s.session().is_open()) return;
    if (const std::optional<Heading> thing = scene_object_heading(s)) {
        cancel_move();
        draw_icon(thing->icon);
        kit::PushFont(kit::Font::Title);
        kit::TextUnformatted(kit::text(thing->title));
        kit::PopFont();
        ImGui::Spacing();
        return thing->body(s);
    }
    const ui::Selection& selection = s.controller.selection();
    if (selection.actors().empty() && selection.lights().empty()) {
        cancel_move();
        if (const std::optional<model::VisZoneId> zone = ui::selected_vis_zone()) draw_vis_zone(s, *zone);
        return;
    }
    // While a box is dragged, `shown` must stay what it was, so nothing is read again until the drag ends.
    const bool     dragging = g_move && std::ranges::equal(g_picked.selected_actors, selection.actors()) && g_picked.lights.size() == selection.lights().size();
    if (!dragging) cancel_move();
    const Picked p = dragging ? g_picked : picked(s);
    const bool   locked = any_locked(s, p);
    if (p.size() == 1 && p.kind) {
        draw_one_name(s, p, locked);
        draw_kind_line(s, p);
    } else {
        draw_many_names(s, p);
    }
    draw_state_line(s, p, locked);
    ImGui::Spacing();
    if (p.actors.empty()) draw_lights(s, p, locked);
    else draw_objects(s, p, locked);
}

const PartRegistration kDetails{Part::Details, draw_details_part};

}  // namespace

// For every selected object: `actor` is the last picked one.
void draw_object_quest(Shell& s, ActorId actor) {
    const Picked p = picked(s);
    kit::BeginDisabled(actor_locked(s, actor) || any_locked(s, p), "why.object.locked");
    draw_quest_choices(s, p);
    kit::EndDisabled();
}

}  // namespace echo::shell
