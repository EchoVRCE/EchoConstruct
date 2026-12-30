// B8 (RCOMBAT): the combat objective cards. Spawn points, flag bases, the capture volume with its zone, the payload
// cart, its track and each track point, the forward spawns' orbs and landing spots: friendly fields, viewport markers
// drawn even when unselected, and handles that move the pieces. Track edits go through ui/payload_track.hpp, one
// undo entry each.
#include <array>
#include <lucide_icons.h>
#include "interact_editors.hpp"
#include "editor_kit.hpp"
#include "volume_shape_editor.hpp"
#include "team_items.hpp"
#include <ui/goal_zones.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/payload_track.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

// 0xAABBGGRR
constexpr u32 kSpawnColour = 0xFFE0C040u, kZoneColour = 0xFF40D0FFu, kTrackColour = 0xFF40A0FFu, kEndColour = 0xFF4040FFu,
              kCheckpointColour = 0xFF40FF80u, kFlagBaseColour = 0xFFFF80C0u, kLandingColour = 0xFFC080FFu;

constexpr FieldSpec kFlags = {.field = "component_flags", .label = "Component flags",
                              .tooltip = "Engine bits for this component. Keep the imported value unless a level needs a specific flag.",
                              .advanced = true};
constexpr std::string_view kHidden[] = {"actorid", "numpooled", "lookup_flags", "props_pad28"};

HandleStyle faded(const HandleContext& h, HandleStyle style) {
    if (h.show_all()) style.colour_rgba = (style.colour_rgba & 0x00FFFFFFu) | 0x80000000u;
    return style;
}

// A marker drag commits outside the controller's move path; the object's motion rows travel with it in the same step.
Result<persist::AuthoredCommand> marker_move(const model::Document& doc, const model::Actor& a, const Trs& next, std::string_view label) {
    Result<persist::AuthoredCommand> cmd = persist::author_set_transform(a.id, a.nodeid, next, a.transform);
    if (!cmd.has_value()) return cmd;
    std::vector<persist::AuthoredCommand> parts;
    const ActorMove move{a.id, a.transform, next};
    add_transform_dependents(doc, std::span<const ActorMove>(&move, 1), parts);
    if (parts.empty()) return cmd;
    parts.insert(parts.begin(), std::move(cmd.value()));
    return persist::author_compound(std::move(parts), std::string(label));
}

// The actor's own position as a draggable marker; a release moves the actor (one undo entry).
void actor_marker(HandleContext& h, u32 id, const model::Actor& a, HandleStyle style, std::string_view label) {
    Vec3 at = a.transform.pos;
    style.locked = style.locked || h.edit().locked();
    if (h.point(id, at, faded(h, style)) != HandleState::Released) return;
    Trs next = a.transform;
    next.pos = at;
    Result<persist::AuthoredCommand> cmd = marker_move(h.document(), a, next, label);
    if (cmd.has_value()) (void)h.edit().submit(std::move(cmd.value()), label);
}

// ── Spawn point
constexpr FieldSpec kSpawnFields[] = {
    {.field = "id", .label = "Spawn number", .tooltip = "Players of a team take spawn points in number order; 1 is used first.",
     .widget = Widget::Int, .min = 0.f, .max = 65535.f, .speed = 1.f},
    {.field = "component_flags", .label = "First spawn", .tooltip = "A primary spawn point is used when a team first enters the map.",
     .widget = Widget::Bool, .flag_bit = 0x10},
    {.field = "component_flags", .label = "Can be the first spawn", .tooltip = "May be chosen as the primary spawn point.",
     .widget = Widget::Bool, .flag_bit = 0x20},
    interact::event_spec("checkpointevent", "Checkpoint event", "Moves this spawn point's team here when the event is sent (forward spawns)."),
};
// The editability triage lists three more spawn settings. SR15SpawnPointCD's record is 48 bytes (name to id and its pads)
// and holds none of them, so the card names them, disabled with the reason, rather than leaving them out silently.
constexpr AbsentField kSpawnAbsent[] = {
    {"Max facing angle", "Not stored on this component: its record ends at the spawn number, so the game decides how far off "
                         "facing a spawn may be."},
    {"Max turn speed", "Not stored on this component: its record ends at the spawn number, so the game decides how fast a "
                       "spawn may turn."},
    {"Sync time", "Not stored on this component: its record ends at the spawn number, so the game decides how long a spawn "
                  "waits to sync."},
};

void spawn_body(EditContext&) { draw_absent_fields(kSpawnAbsent); }

const ComponentEditorRegistration kSpawn{{.type_name = "CR15SpawnPointCR", .title = "Spawn point", .fields = kSpawnFields, .hidden = kHidden,
                                          .draw = spawn_body,
                                          .handles = [](HandleContext& h) {
                                              actor_marker(h, 0, h.actor(), {.colour_rgba = kSpawnColour, .label = "Spawn"}, "Move spawn point");
                                          },
                                          .handles_when_unselected = true}};

// ── Flag base (the arena goal, the CTF base)
constexpr FieldSpec radius_spec(std::string_view field, std::string_view label, std::string_view tooltip,
                                std::string_view group = "Score zones") {
    return {.field = field, .label = label, .tooltip = tooltip, .widget = Widget::Float, .min = 0.f, .max = 1000.f, .speed = 0.05f, .unit = "m",
            .group = group};
}
constexpr FieldSpec kFlagBaseFields[] = {
    {.field = "teamid", .label = "Team", .tooltip = "The team whose goal this is.", .widget = Widget::Enum, .items = kTeamItems},
    kFlags,
    radius_spec("scorezone0.radius", "Score zone 1 radius", "Radius of the first score zone around its centre (mpl_arena_a: 8 m). 0: unused."),
    radius_spec("scorezone1.radius", "Score zone 2 radius", "Radius of the second score zone around its centre (mpl_arena_a: 250 m). 0: unused."),
    radius_spec("scorezone2.radius", "Score zone 3 radius", "Radius of the third score zone around its centre (mpl_arena_a: 0, unused). 0: unused."),
    radius_spec("goalsphere.radius", "Goal sphere radius", "Radius of the goal sphere around its centre. 0: unused."),
    radius_spec("shotongoalsphere.radius", "Shot-on-goal radius", "Radius of the shot-on-goal sphere around its centre. 0: unused."),
    {.field = "goalbox.half", .label = "Scoring box half size",
     .tooltip = "Half the size of the goal's scoring box along its own axes, at the goal's imported scale (mpl_arena_a: 1.11, 1.1, "
                "0.04 m). Scaling the goal multiplies it at export.",
     .widget = Widget::Vec3, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "m", .group = "Score zones"},
    radius_spec("respawnsphere.radius", "Respawn sphere radius", "Radius of the sphere a dropped flag returns to (mpl_arena_a: 0, unused). 0: unused.",
                "Flag return"),
    {.field = "respawnbox.half", .label = "Respawn box half size",
     .tooltip = "Half the size of the box a dropped flag returns to, along its own axes, at the goal's imported scale (mpl_arena_a: 0, unused). "
                "0: unused.",
     .widget = Widget::Vec3, .min = 0.f, .max = 100.f, .speed = 0.01f, .unit = "m", .group = "Flag return"},
};

// The volumes are drawn and dragged where the export puts them (ui/goal_zones.hpp). A selected goal also shows its
// unused (zero-size) volumes, small and faint on the goal: dragging one gives it that size.
constexpr std::string_view kUnusedZoneLabels[] = {"Respawn box (unused)",  "Goal box (unused)",     "Respawn sphere (unused)",
                                                  "Goal sphere (unused)",  "Shot on goal (unused)", "Score zone 1 (unused)",
                                                  "Score zone 2 (unused)", "Score zone 3 (unused)"};
static_assert(std::size(kUnusedZoneLabels) == std::size(ui::kGoalZones));

template <class T>
bool same_bits(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

void goal_zone_handle(HandleContext& h, const PlacementPoses& poses, u32 index) {
    const ui::GoalZoneSpec&           spec = ui::kGoalZones[index];
    const std::optional<ui::GoalZone> stored = ui::read_goal_zone(h.component(), spec);
    if (!stored || (!stored->used && h.show_all())) return;
    const ui::GoalZone shown = ui::goal_zone_world(poses, h.actor(), spec, *stored);
    HandleStyle        style = faded(h, {.colour_rgba = kFlagBaseColour, .dashed = spec.shape == ui::GoalZoneShape::Sphere,
                                         .label = shown.used ? spec.label : kUnusedZoneLabels[index], .locked = h.edit().locked()});
    if (!shown.used) style.colour_rgba = (style.colour_rgba & 0x00FFFFFFu) | 0x60000000u;
    ui::GoalZone world = shown;
    const u32    id = 1 + index;
    if (spec.shape == ui::GoalZoneShape::Box) {
        Obb box{shown.centre, shown.rotation, shown.half};
        if (h.box(id, box, style) != HandleState::Released) return;
        world.centre = box.pos;
        world.rotation = box.rot;
        world.half = box.half;
    } else {
        f32 radius = shown.half.x;
        if (h.sphere(id, world.centre, radius, style) != HandleState::Released) return;
        world.half = {radius, radius, radius};
    }
    // A click that moved nothing writes nothing, so it never turns an unused volume on.
    if (same_bits(world.centre, shown.centre) && same_bits(world.rotation, shown.rotation) && same_bits(world.half, shown.half)) return;
    EditContext& edit = h.edit();
    for (auto& [field, value] : ui::goal_zone_writes(h.component(), spec, ui::goal_zone_stored(poses, h.actor(), spec, world))) {
        edit.stage(field, std::move(value));
    }
    if (edit.dragging()) (void)edit.commit(std::string("Resize ") + std::string(spec.label));
}

void flag_base_handles(HandleContext& h) {
    actor_marker(h, 0, h.actor(), {.colour_rgba = kFlagBaseColour, .label = "Flag base"}, "Move flag base");
    const PlacementPoses& poses = ui::goal_zone_poses(h.edit().controller());
    for (u32 i = 0; i < std::size(ui::kGoalZones); ++i) goal_zone_handle(h, poses, i);
}

const ComponentEditorRegistration kFlagBase{{.type_name = "CR15FlagBaseCR", .title = "Goal", .fields = kFlagBaseFields, .hidden = kHidden,
                                             .handles = flag_base_handles, .handles_when_unselected = true}};

// ── Capture volume and its zone
template <class T>
T bytes_at(const std::vector<u8>& b, std::size_t at) {
    T v{};
    if (at + sizeof v <= b.size()) std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

// The zone the volume carries on its own node (a kit-placed capture point), drawn where the volume now stands.
// A stock map's zone stays a level shape; the card names it instead.
const model::SceneShape* carried_zone(const model::Actor& a, u64 key) {
    if (!a.scene_node) return nullptr;
    for (const model::SceneShape& s : a.scene_node->shapes)
        if (s.key == key) return &s;
    return nullptr;
}

std::optional<u64> zone_key(const EditContext& edit) {
    if (edit.row_count("shapes") == 0) return std::nullopt;
    const model::FieldValue* v = edit.value(RowRef{"shapes", 0}, "shape.nodeid");
    const auto* sym = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    if (sym == nullptr) return std::nullopt;
    return static_cast<u64>(*sym);
}

void zone_handles(HandleContext& h) {
    const model::Actor& a = h.actor();
    actor_marker(h, 0, a, {.colour_rgba = kZoneColour, .label = "Capture point"}, "Move capture point");
    owned_shape_handles(h, kZoneColour, "Capture zone");
}

void zone_body(EditContext& edit) {
    const std::optional<u64> key = zone_key(edit);
    kit::SubHeading("Capture zone");
    if (!key) {
        banner(kit::Tone::Warn, "This capture point names no zone, so no team can capture it.");
        return;
    }
    if (carried_zone(edit.actor(), *key) != nullptr) {
        ::echo::shell::kit::TextWrapped("The zone moves with this capture point. Move the point to move where teams stand to capture it.");
    } else {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("The zone is the map's own shape %s. It moves with this capture point, unless another object uses the same zone.",
                           display_symbol(edit.names(), *key).c_str()));
    }
}

constexpr FieldSpec kCaptureFields[] = {
    {.field = "capturetimejsonname", .label = "Capture time setting", .tooltip = "The rules setting that says how long a capture takes.",
     .widget = Widget::Symbol, .read_only = true},
    kFlags,
};
const ComponentEditorRegistration kCapture{{.type_name = "CR15NetCaptureVolumeCR", .title = "Capture point", .fields = kCaptureFields,
                                            .hidden = kHidden, .draw = zone_body, .handles = zone_handles, .handles_when_unselected = true}};

// ── Payload cart
#define ECHO_BY_THE_RULES " A combat match takes this from Game mode, All score and time rules, Payload."
constexpr FieldSpec kPayloadFields[] = {
    {.field = "maxmps", .label = "Top speed", .tooltip = "The cart's fastest speed along the track." ECHO_BY_THE_RULES, .min = 0.f,
     .max = 50.f, .speed = 0.05f, .unit = "m/s"},
    {.field = "accmpss", .label = "Acceleration", .tooltip = "How quickly the cart gets up to speed.", .min = 0.f, .max = 50.f,
     .speed = 0.05f, .unit = "m/s2"},
    {.field = "revdelays", .label = "Roll-back delay", .tooltip = "How long the cart waits with nobody pushing before it rolls back.",
     .min = 0.f, .max = 600.f, .speed = 0.1f, .unit = "s"},
    {.field = "att1mult", .label = "Speed with 1 pusher", .tooltip = "Share of top speed with one attacker at the cart. A combat match doesn't take this and has no rule for it: "
                                                                       "one attacker gives the Payload top speed in Game mode, All score and time rules, Payload.",
     .min = 0.f, .max = 10.f, .speed = 0.01f, .group = "Pushing"},
    {.field = "att2mult", .label = "Speed with 2 pushers", .tooltip = "Share of top speed with two attackers at the cart." ECHO_BY_THE_RULES,
     .min = 0.f, .max = 10.f, .speed = 0.01f, .group = "Pushing"},
    {.field = "att3mult", .label = "Speed with 3 pushers", .tooltip = "Share of top speed with three attackers at the cart." ECHO_BY_THE_RULES,
     .min = 0.f, .max = 10.f, .speed = 0.01f, .group = "Pushing"},
    {.field = "att4mult", .label = "Speed with 4 pushers", .tooltip = "Share of top speed with four attackers at the cart." ECHO_BY_THE_RULES,
     .min = 0.f, .max = 10.f, .speed = 0.01f, .group = "Pushing"},
#undef ECHO_BY_THE_RULES
    {.field = "revmult", .label = "Roll-back speed", .tooltip = "Share of top speed when the cart rolls back.", .min = 0.f, .max = 10.f,
     .speed = 0.01f, .group = "Rolling back"},
    {.field = "revmultperdef", .label = "Roll-back per defender", .tooltip = "Extra roll-back speed for each defender at the cart.",
     .min = 0.f, .max = 10.f, .speed = 0.01f, .group = "Rolling back"},
    {.field = "slowrevscale", .label = "Slow roll-back scale", .tooltip = "Roll-back speed scale when slow roll-back is on.", .min = 0.f,
     .max = 10.f, .speed = 0.01f, .group = "Rolling back"},
    {.field = "component_flags", .label = "Never rolls back", .tooltip = "The cart stays where the attackers left it.",
     .widget = Widget::Bool, .group = "Rolling back", .flag_bit = 0x10},
    {.field = "component_flags", .label = "Rolls back slowly", .tooltip = "Roll-back uses the slow roll-back scale.",
     .widget = Widget::Bool, .group = "Rolling back", .flag_bit = 0x20},
};
const ComponentEditorRegistration kPayload{{.type_name = "CR15NetPayloadCR", .title = "Payload cart", .fields = kPayloadFields, .hidden = kHidden}};

// ── The track: drawn on the cart's track mover, edited point by point
void submit_track_edit(Scope& scope, Result<persist::AuthoredCommand> cmd, std::string_view label, std::string& refusal) {
    if (!cmd.has_value()) {
        refusal = cmd.diagnostics().empty() ? "The track edit was refused." : cmd.diagnostics().front().message;
        return;
    }
    const Status s = scope.submit(std::move(cmd.value()), label);
    refusal = s.ok() || s.diagnostics().empty() ? std::string() : s.diagnostics().front().message;
}

Vec3 beyond(const PayloadTrack& t, std::size_t i) {
    const Vec3 p = t.points[i].position;
    const Vec3 q = i + 1 < t.points.size() ? t.points[i + 1].position : (i > 0 ? Vec3{2.f * p.x - t.points[i - 1].position.x,
                                                                                      2.f * p.y - t.points[i - 1].position.y,
                                                                                      2.f * p.z - t.points[i - 1].position.z}
                                                                               : Vec3{p.x + 2.f, p.y, p.z});
    return {(p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f, (p.z + q.z) * 0.5f};
}

u32 point_colour(const TrackPoint& p) {
    if (p.flags & kTrackFinalFlag) return kEndColour;
    if (p.flags & (kTrackCheckpointFlag | kTrackMajorCheckpointFlag)) return kCheckpointColour;
    return kTrackColour;
}

void track_list(EditContext& edit, ActorId focus) {
    static std::string refusal;
    Result<PayloadTrack> track = payload_track(edit.document(), focus);
    kit::SubHeading("Track");
    if (!track.has_value()) {
        bannerf(kit::Tone::Warn, "%s", track.diagnostics().empty() ? "No track." : track.diagnostics().front().message.c_str());
        return;
    }
    const PayloadTrack& t = track.value();
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%zu points from the cart's start to the end. Drag the points in the viewport to reshape the track.", t.points.size()));
    if (t.points.empty()) kit::EmptyState(ICON_LC_LIST, "No track points", "The payload has no track to follow yet.");
    ::echo::shell::kit::BeginDisabled(edit.locked(), "why.object.locked");
    if (ImGui::BeginTable("##track", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.f, ImGui::GetTextLineHeightWithSpacing() * 10.f))) {
        for (std::size_t i = 0; i < t.points.size(); ++i) {
            const TrackPoint& p = t.points[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ::echo::shell::kit::Text(::echo::shell::kit::format("%zu", i + 1));
            ImGui::TableNextColumn();
            const char* kind = (p.flags & kTrackFinalFlag) ? "End" : (p.flags & kTrackMajorCheckpointFlag) ? "Major checkpoint"
                               : (p.flags & kTrackCheckpointFlag) ? "Checkpoint" : "Point";
            if (::echo::shell::kit::Selectable(::echo::shell::kit::label(kind), p.id == focus, ImGuiSelectableFlags_None)) edit.navigate({NavTarget::Kind::Actor, static_cast<u64>(p.id)});
            ImGui::TableNextColumn();
            if (kit::Button("+", kit::Kind::Secondary, kit::Size::Sm)) submit_track_edit(edit, author_insert_track_point(edit.document(), p.id, beyond(t, i), edit.map_name()),
                                                           "Add track point", refusal);
            if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Add a point after this one, halfway to the next.");
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(i == 0, "why.list.first");
            if (ImGui::ArrowButton("##up", ImGuiDir_Up)) submit_track_edit(edit, author_move_track_point(edit.document(), p.id, i - 1), "Reorder track", refusal);
            ::echo::shell::kit::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ::echo::shell::kit::SetTooltip(::echo::shell::kit::format(i == 0 ? "This is the first point." : "Move this point one place earlier on the track."));
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(i + 1 == t.points.size(), "why.list.last");
            if (ImGui::ArrowButton("##down", ImGuiDir_Down)) submit_track_edit(edit, author_move_track_point(edit.document(), p.id, i + 1), "Reorder track", refusal);
            ::echo::shell::kit::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ::echo::shell::kit::SetTooltip(::echo::shell::kit::format(i + 1 == t.points.size() ? "This is the last point." : "Move this point one place later on the track."));
            ImGui::SameLine();
            ::echo::shell::kit::BeginDisabled(t.points.size() <= 2, "why.track.min_points");
            if (kit::Button("x", kit::Kind::Secondary, kit::Size::Sm)) submit_track_edit(edit, author_delete_track_point(edit.document(), p.id), "Delete track point", refusal);
            ::echo::shell::kit::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ::echo::shell::kit::SetTooltip(::echo::shell::kit::format(t.points.size() <= 2 ? "A track needs at least two points." : "Delete this point; the track joins its neighbours."));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ::echo::shell::kit::EndDisabled();
    if (!refusal.empty()) banner(kit::Tone::Error, ui::shown_text(refusal.c_str()));
}

void track_handles(HandleContext& h, std::optional<ActorId> focus) {
    Result<PayloadTrack> track = payload_track(h.document(), focus);
    if (!track.has_value()) return;
    const PayloadTrack& t = track.value();
    const bool locked = h.edit().locked();
    for (std::size_t i = 0; i < t.points.size(); ++i) {
        const TrackPoint& p = t.points[i];
        const u32 id = static_cast<u32>(2 * i);
        if (i + 1 < t.points.size()) {
            Vec3 a = p.position, b = t.points[i + 1].position;
            (void)h.line(id + 1, a, b, faded(h, {.colour_rgba = kTrackColour, .locked = true}));
        }
        Vec3 at = p.position;
        const HandleState state = h.point(id, at, faded(h, {.colour_rgba = point_colour(p), .locked = locked}));
        if (state == HandleState::Released) {
            const model::Actor* a = model::find_actor(h.document(), p.id);
            if (a == nullptr) continue;
            Trs next = a->transform;
            next.pos = at;
            Result<persist::AuthoredCommand> cmd = marker_move(h.document(), *a, next, "Move track point");
            if (cmd.has_value()) (void)h.edit().submit(std::move(cmd.value()), "Move track point");
            return;
        }
        switch (h.action(id)) {
            case HandleAction::Delete: {
                Result<persist::AuthoredCommand> cmd = author_delete_track_point(h.document(), p.id);
                if (cmd.has_value()) (void)h.edit().submit(std::move(cmd.value()), "Delete track point");
                return;
            }
            case HandleAction::Duplicate: {
                Result<persist::AuthoredCommand> cmd = author_insert_track_point(h.document(), p.id, beyond(t, i), h.edit().map_name());
                if (cmd.has_value()) (void)h.edit().submit(std::move(cmd.value()), "Add track point");
                return;
            }
            case HandleAction::None: break;
        }
    }
}

constexpr FieldSpec kTrackMoverFields[] = {
    {.field = "starttrackpoint.nodeid", .label = "First point", .tooltip = "Where the cart starts. Reorder points in the track list to change it.",
     .read_only = true},
    kFlags,
};
constexpr std::string_view kTrackMoverHidden[] = {"actorid", "numpooled", "lookup_flags", "props_pad28", "starttrackpoint.type", "starttrackpoint.pad"};
const ComponentEditorRegistration kTrackMover{{.type_name = "CR15NetTrackMoverCR", .title = "Payload track", .fields = kTrackMoverFields,
                                               .hidden = kTrackMoverHidden,
                                               .draw = [](EditContext& edit) { track_list(edit, edit.actor().id); },
                                               .handles = [](HandleContext& h) { track_handles(h, h.actor().id); },
                                               .handles_when_unselected = true}};

constexpr FieldSpec kTrackPointFields[] = {
    {.field = "component_flags", .label = "End of the track", .tooltip = "The cart reaching this point ends the match. Always the last point.",
     .widget = Widget::Bool, .read_only = true, .flag_bit = kTrackFinalFlag},
    {.field = "component_flags", .label = "Checkpoint", .tooltip = "Reaching this point gives the attackers more time and moves their spawns forward.",
     .widget = Widget::Bool, .flag_bit = kTrackCheckpointFlag},
    {.field = "component_flags", .label = "Major checkpoint", .tooltip = "A checkpoint the cart cannot roll back past.",
     .widget = Widget::Bool, .flag_bit = kTrackMajorCheckpointFlag},
    interact::event_spec("completionevent", "Reached event", "Sent when the cart reaches this point."),
    {.field = "nexttrack.nodeid", .label = "Next point", .tooltip = "Set by the track list's order.", .read_only = true},
};
constexpr std::string_view kTrackPointHidden[] = {"actorid", "numpooled", "lookup_flags", "props_pad28", "nexttrack.type", "nexttrack.pad"};
const ComponentEditorRegistration kTrackPoint{{.type_name = "CR15TrackPointCR", .title = "Track point", .fields = kTrackPointFields,
                                               .hidden = kTrackPointHidden,
                                               .draw = [](EditContext& edit) { track_list(edit, edit.actor().id); },
                                               .handles = [](HandleContext& h) {
                                                   if (h.show_all()) return;   // the cart's card draws the whole track once
                                                   track_handles(h, h.actor().id);
                                               },
                                               .handles_when_unselected = false}};

// ── Forward spawns: the orb's card lists its landing spots; every landing spot has a marker, linked to its orb
void forward_spawn_section(ActorContext& ctx) {
    bool found = false;
    for (const ForwardSpawn& spawn : forward_spawns(ctx.document())) {
        if (spawn.orb != ctx.actor().id) continue;
        found = true;
        ::echo::shell::kit::TextWrapped("A player who touches this orb is sent forward to one of its landing spots; the game switches spots as "
                           "the cart passes its checkpoints. Drag a spot's marker in the viewport to move it.");
        for (std::size_t i = 0; i < spawn.landings.size(); ++i) {
            const ForwardSpawnLanding& landing = spawn.landings[i];
            ImGui::PushID(static_cast<int>(i));
            ::echo::shell::kit::Text(::echo::shell::kit::format("Landing spot %zu  (%.1f, %.1f, %.1f)", i + 1, landing.position.x, landing.position.y, landing.position.z));
            ImGui::SameLine();
            if (kit::Button("Select", kit::Kind::Secondary, kit::Size::Sm)) ctx.navigate({NavTarget::Kind::Actor, static_cast<u64>(landing.id)});
            ImGui::PopID();
        }
        if (spawn.landings.empty())
            banner(kit::Tone::Warn, "This orb has no landing spot in the map, so touching it sends nobody forward.");
        if (!spawn.missing.empty())
            bannerf(kit::Tone::Warn, "This orb's script names %zu object(s) the map doesn't have.", spawn.missing.size());
    }
    if (!found) kit::EmptyState(nullptr, nullptr, "No forward spawn in this level uses this orb.");
}
const ActorSectionRegistration kForwardSpawnSection{{.title = "Forward spawn", .applies = is_forward_spawn, .draw = forward_spawn_section}};

void landing_markers(OverlayHandleContext& h) {
    const model::Document& doc = h.document();
    static std::vector<ForwardSpawn> spawns;   // their ids only: the positions are read below
    static std::array<u64, 2>        read_at{~u64{0}, 0};
    if (const std::array<u64, 2> now{h.document_generation(), h.content_revision()}; read_at != now) {
        spawns = forward_spawns(doc);
        read_at = now;
    }
    for (const ForwardSpawn& spawn : spawns) {
        for (std::size_t i = 0; i < spawn.landings.size(); ++i) {
            const model::Actor* a = model::find_actor(doc, spawn.landings[i].id);
            if (a == nullptr) continue;
            char label[32];
            std::snprintf(label, sizeof label, "Forward spawn %zu", i + 1);
            const u64 key = static_cast<u64>(a->nodeid);
            Vec3 at = a->transform.pos;
            if (h.point(static_cast<u32>(key ^ (key >> 32)), at, {.colour_rgba = kLandingColour, .label = label, .link_to = spawn.orb, .owner = a->id})
                != HandleState::Released)
                continue;
            Trs next = a->transform;
            next.pos = at;
            Result<persist::AuthoredCommand> cmd = marker_move(h.document(), *a, next, "Move forward spawn landing");
            if (cmd.has_value()) (void)h.submit(std::move(cmd.value()), "Move forward spawn landing");
        }
    }
}
bool always_on() { return true; }
const HandleOverlayRegistration kLandingMarkers{{"Forward spawns", always_on, landing_markers}};

}  // namespace

}  // namespace echo::ui::inspect
