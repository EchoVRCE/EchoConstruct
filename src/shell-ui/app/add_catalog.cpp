// run_add: each kAddCatalog row calls what the older menu item for it calls, at the AddPlace point when there is one.
// draw_add_menu is the "Add" submenu of the app menu and both context menus.
#include "add_catalog.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

#include <echo/codecs/emitters.hpp>
#include <ui/audio_parts.hpp>
#include <ui/decal_place.hpp>
#include <ui/event_xref.hpp>
#include <ui/map_builder.hpp>
#include <ui/mover_path.hpp>
#include <ui/payload_track.hpp>
#include <ui/place_tools.hpp>
#include <ui/prefabs.hpp>
#include <ui/probe_fit.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/volume_kinds.hpp>

#include "add_popup.hpp"
#include "bake_ui.hpp"
#include "collision_overlay_ui.hpp"
#include "commands.hpp"
#include "frame_hooks.hpp"
#include "gizmo_overlay.hpp"
#include "library_panel.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "placement_vary.hpp"
#include "screens_page.hpp"
#include "shell.hpp"
#include "sound_zones_card.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "vertex_snap.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr const char* kNoLevel = "Open or make a map first";
constexpr const char* kNoTrack = "Select a track point or the payload cart first.";
constexpr const char* kNoBake = "Reflection points need the lighting tools; Finish lighting says what is missing.";
constexpr const char* kNeedsGame = "Needs the game's files: Settings > Game";
constexpr const char* kCensusWorking = "Working out object kinds from the stock levels...";
constexpr const char* kNoStockKind = "None of the stock levels this install has carries one.";
constexpr const char* kKindNeedsModel = "The game's own ones carry a model: place one from the Library.";
constexpr const char* kGoalNeedsSet = "A goal can't be placed by itself yet. Arena match, in the Library under Gameplay, brings both goals and the disc.";

bool g_wrong_target = false;   // --add-mutant wrong-target: every row ignores the clicked point
bool g_no_goal_row = false;    // --add-mutant no-goal-row

struct Groups {
    std::array<AddItem, std::size(kAddCatalog)>  items{};   // by category, each category's rows in table order
    std::array<AddGroup, std::size(kAddCatalog)> rows{};
    std::size_t                                  count{};
};

constexpr Groups make_groups() {
    Groups      g;
    std::size_t placed = 0;
    for (std::size_t i = 0; i < std::size(kAddCatalog); ++i) {
        const std::string_view name = kAddCatalog[i].category;
        bool seen = false;
        for (std::size_t k = 0; k < g.count; ++k) seen = seen || g.rows[k].name == name;
        if (seen) continue;
        AddGroup& group = g.rows[g.count++];
        group.name = name;
        group.first = static_cast<u8>(placed);
        for (std::size_t j = i; j < std::size(kAddCatalog); ++j)
            if (std::string_view(kAddCatalog[j].category) == name) g.items[placed++] = kAddCatalog[j].id;
        group.end = static_cast<u8>(placed);
    }
    return g;
}
constexpr Groups kGroups = make_groups();
static_assert(kGroups.rows[kGroups.count - 1].end == std::size(kAddCatalog), "every kAddCatalog row is in one category");

CsNameHash template_system(AddItem item) {
    static const std::array<CsNameHash, std::size(kAddCatalog)> systems = [] {
        std::array<CsNameHash, std::size(kAddCatalog)> out{};
        for (std::size_t i = 0; i < out.size(); ++i)
            if (const char* type = add_template_type(static_cast<AddItem>(i))) out[i] = codecs::system_of_type(type);
        return out;
    }();
    return systems[static_cast<std::size_t>(item)];
}

// Why a template row cannot place yet; nullptr once the census knows its kind and the kind needs no model.
const char* template_unavailable(Shell& s, AddItem item) {
    refresh_stock_census(s);
    switch (stock_census_state()) {
        case CensusState::Ready:       break;
        case CensusState::Unavailable: return kNeedsGame;
        default:                       return kCensusWorking;
    }
    const ObjectKind* kind = requirements_for(template_system(item));
    if (kind == nullptr) return kNoStockKind;
    if (!kind->needs_mesh) return nullptr;
    return item == AddItem::Goal ? kGoalNeedsSet : kKindNeedsModel;
}

// ER-09: a result that only says nothing changed is neutral, logged grey with no error icon.
bool neutral_code(std::string_view code) {
    constexpr std::string_view kNeutral[] = {"BAKE.CANCELLED", "KIT.ALREADY_HAS", "KIT.NOTHING_TO_ADD",
                                             "TEMPLATE.NOTHING_MISSING", "E1.REPARENT.UNCHANGED", "SCR.GRAPH.EMPTY",
                                             "PLAY.EXITED", "UI.NEW.CANCELLED"};
    for (const std::string_view n : kNeutral)
        if (code == n) return true;
    return code.ends_with("_CANCELLED");
}

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics())
        log(s, neutral_code(d.code) ? LogLevel::Info : log_level(d), d.message);
}

bool reported(Shell& s, const Status& status) {
    report(s, status);
    return status.ok();
}

Trs trs_at(Vec3 point) {
    Trs at;
    at.pos = point;
    return at;
}

std::optional<Vec3> clicked(const AddPlace& place) { return g_wrong_target ? std::nullopt : place.at; }

Vec3 place_point(const Shell& s, const AddPlace& place) {
    const std::optional<Vec3> at = clicked(place);
    return at ? *at : viewport_centre_surface(s);
}

// A point goes after the selected track point, or at the end of the selected cart's track.
std::optional<ActorId> track_point_after(Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    if (picked.size() != 1) return std::nullopt;
    const model::Actor* a = model::find_actor(s.controller.document(), picked.front());
    if (a == nullptr) return std::nullopt;
    if (ui::is_track_point(*a)) return a->id;
    if (!ui::is_track_mover(*a)) return std::nullopt;
    Result<ui::PayloadTrack> track = ui::payload_track(s.controller.document(), a->id);
    if (!track.has_value() || track.value().points.empty()) return std::nullopt;
    return track.value().points.back().id;
}

bool add_track_point(Shell& s, const AddPlace& place) {
    const std::optional<ActorId> after = track_point_after(s);
    if (!after) return false;
    Result<persist::AuthoredCommand> cmd = ui::author_insert_track_point(s.controller.document(), *after, place_point(s, place), s.session().map_name());
    const Status done = cmd.has_value() ? s.controller.submit_command(std::move(cmd.value()), "Add track point")
                                        : Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return reported(s, done);
}

// The probe sits half a metre off the surface, toward the camera that is looking at it.
bool add_reflection_probe(Shell& s, const AddPlace& place) {
    if (!bake_available(s)) {
        log(s, LogLevel::Warning, bake_unavailable_reason(s));
        return false;
    }
    const Vec3 point = place_point(s, place);
    const Vec3 eye = s.viewport.camera.eye;
    Vec3       normal{eye.x - point.x, eye.y - point.y, eye.z - point.z};
    const f32  length = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    normal = length > 1e-4f ? Vec3{normal.x / length, normal.y / length, normal.z / length} : Vec3{0.f, 1.f, 0.f};
    const Status added = ui::add_reflection_probe_here(s.controller, ui::snapshot_for_export(s.session()), ui::SurfaceHit{point, normal});
    for (const Diagnostic& d : added.diagnostics()) log(s, added.ok() ? LogLevel::Warning : LogLevel::Error, d.message);
    if (!added.ok()) return false;
    log(s, LogLevel::Success, "Added a reflection point half a metre off the surface. Finish the lighting to use it; Undo removes it.");
    refresh_probe_coverage(s);
    return true;
}

// Without a clicked point a spawn, trigger or teleport runs its Gameplay menu command, as before.
bool add_by_command(Shell& s, Command command) {
    if (!command_enabled(s, command)) return false;
    run_command(s, command);
    return true;
}

bool add_spawn_point(Shell& s, model::gameplay::Team team, Command command, const AddPlace& place) {
    const std::optional<Vec3> at = clicked(place);
    if (!at) return add_by_command(s, command);
    return reported(s, s.controller.add_spawn_at(team, trs_at(*at)));
}

bool add_trigger(Shell& s, const AddPlace& place) {
    const std::optional<Vec3> at = clicked(place);
    if (!at) return add_by_command(s, Command::AddTriggerVolume);
    Trs where = trs_at(*at);
    where.pos.y += ui::kTriggerVolumeHalf.y;   // resting on the surface, as the menu command places it
    return reported(s, s.controller.add_trigger_volume(where));
}

// The old fixed Kill volume, Checkpoint and Trigger volume rows are aliases of their volume kinds (FW 2.2).
bool add_volume_alias(Shell& s, std::string_view kind, const AddPlace& place) {
    return reported(s, place_volume_kind(s, kind, AddPlace{clicked(place), place.normal}));
}

bool add_teleport_at(Shell& s, const AddPlace& place) {
    const std::optional<Vec3> at = clicked(place);
    if (!at) return add_by_command(s, Command::AddTeleport);
    return reported(s, s.controller.add_teleport(trs_at(*at)));
}

bool add_from_template(Shell& s, AddItem item, const AddPlace& place) {
    if (const char* reason = template_unavailable(s, item)) {
        log(s, LogLevel::Warning, std::string(add_entry(item).label) + ": " + reason);
        return false;
    }
    return request_from_template(s, template_system(item), place_point(s, place));
}

ui::SurfaceHit facing_camera(const Shell& s, Vec3 point) {
    const Vec3 eye = s.viewport.camera.eye;
    Vec3       normal{eye.x - point.x, eye.y - point.y, eye.z - point.z};
    const f32  length = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    normal = length > 1e-4f ? Vec3{normal.x / length, normal.y / length, normal.z / length} : Vec3{0.f, 1.f, 0.f};
    return {point, normal};
}

// The clicked surface; without a click, the surface at the viewport's centre; on the sky, the centre point facing the camera.
ui::SurfaceHit decal_surface(const Shell& s, const AddPlace& place) {
    if (const std::optional<Vec3> at = clicked(place)) return place.normal ? ui::SurfaceHit{*at, *place.normal} : facing_camera(s, *at);
    const ViewportView& v = s.viewport;
    const ImVec2 centre(static_cast<f32>(v.texture_width) * 0.5f, static_cast<f32>(v.texture_height) * 0.5f);
    if (const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, centre)) return *hit;
    return facing_camera(s, viewport_centre_surface(s));
}

bool add_decal(Shell& s, const AddPlace& place) {
    if (const char* reason = template_unavailable(s, AddItem::Decal)) {
        log(s, LogLevel::Warning, std::string("Decal: ") + reason);
        return false;
    }
    const ui::SurfaceHit     hit = decal_surface(s, place);
    const ui::DecalPlacement where = ui::decal_placement(hit.point, hit.normal, s.viewport.camera.up(), s.viewport.camera.forward());
    return request_from_template(s, template_system(AddItem::Decal), where.pos, where.rot);
}

bool add_culling_zone(Shell& s, const AddPlace& place) {
    Obb box = new_vis_zone_box(s);
    if (const std::optional<Vec3> at = clicked(place)) box.pos = *at;
    return reported(s, ui::add_vis_zone(s.controller, box));
}

void open_game_setup(Shell& s) {
    if (new_frame()) set_ui_mode(s, UiMode::Gamemode);
    else show_panel("Gamemode");
}

}  // namespace

const std::vector<persist::LibraryKiosk>& library_kiosks(Shell& s) {
    static std::filesystem::path              read_for;
    static std::vector<persist::LibraryKiosk> found;
    if (read_for != s.settings.roster) {
        read_for = s.settings.roster;
        const Result<std::vector<persist::LibraryKiosk>> read = s.controller.library_kiosks(read_for);
        if (!read.has_value()) report(s, Status(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end())));
        found = read.has_value() ? read.value() : std::vector<persist::LibraryKiosk>{};
    }
    return found;
}

const persist::LibraryKiosk* draw_kiosk_items(Shell& s) {
    const std::vector<persist::LibraryKiosk>& kiosks = library_kiosks(s);
    if (kiosks.empty()) kit::TextDisabled(kit::format("%s", "No kiosks on the levels this install has."));
    const persist::LibraryKiosk* picked = nullptr;
    for (const persist::LibraryKiosk& kiosk : kiosks) {
        if (kit::MenuItem(ui::shown_text(kiosk.kiosk.title.c_str()))) picked = &kiosk;
        kit::SetItemTooltip(kit::format("%s", kiosk.note.c_str()));
    }
    return picked;
}

namespace {

void draw_kiosk_choices(Shell& s, const AddPlace& place) {
    if (const persist::LibraryKiosk* picked = draw_kiosk_items(s)) report(s, s.controller.add_library_kiosk(*picked, trs_at(place_point(s, place))));
}

struct SoundSearch {
    char                                             filter[64]{};
    std::string                                      searched{"\x01"};
    std::shared_ptr<const ui::SoundEventCatalog>     searched_in;   // keeps `hits` valid when a new list arrives
    std::vector<const ui::SoundEvent*>               hits;
};

void draw_sound_choices(Shell& s, const AddPlace& place) {
    static SoundSearch q;
    const std::shared_ptr<const ui::SoundEventCatalog> catalog = ui::sound_events();
    if (catalog->empty()) {
        kit::TextDisabled("The game's sound list is still being read.");
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22.f);
    kit::InputTextWithHint(kit::label("##add_sound_filter"), "Search by bank, name or id", q.filter, sizeof q.filter);
    if (q.searched != q.filter || q.searched_in != catalog) {
        q.searched = q.filter;
        q.searched_in = catalog;
        catalog->search(q.searched, q.hits);
    }
    kit::TextDisabled(kit::format("%zu sounds", q.hits.size()));
    if (ImGui::BeginChild("##add_sound_list", ImVec2(ImGui::GetFontSize() * 24.f, ImGui::GetFontSize() * 18.f))) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(q.hits.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                ImGui::PushID(i);
                if (kit::MenuItem(ui::shown_text(q.hits[static_cast<std::size_t>(i)]->label.c_str())))
                    report(s, s.controller.add_ambient_sound(q.hits[static_cast<std::size_t>(i)]->id, trs_at(place_point(s, place))));
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
}

std::array<std::string, std::size(kAddCatalog)> make_menu_labels() {
    std::array<std::string, std::size(kAddCatalog)> labels;
    for (std::size_t i = 0; i < std::size(kAddCatalog); ++i)
        labels[i] = std::string(kAddCatalog[i].icon) + "  " + kAddCatalog[i].label;
    return labels;
}

}  // namespace

std::span<const AddGroup> add_groups() { return {kGroups.rows.data(), kGroups.count}; }

std::span<const AddItem> add_group_items(const AddGroup& g) {
    return {kGroups.items.data() + g.first, static_cast<std::size_t>(g.end - g.first)};
}

bool add_row_listed(AddItem item) { return !(g_no_goal_row && item == AddItem::Goal); }

const char* add_menu_label(AddItem item) {
    static const std::array<std::string, std::size(kAddCatalog)> labels = make_menu_labels();
    return labels[static_cast<std::size_t>(item)].c_str();
}

const char* add_disabled_reason(Shell& s, AddItem item) {
    if (!s.session().is_open()) return kNoLevel;
    if (item == AddItem::TrackPoint && !track_point_after(s)) return kNoTrack;
    if (item == AddItem::ReflectionProbe && !bake_available(s)) return kNoBake;
    // A kill zone needs no example to copy: place_volume_kind makes one from scratch.
    if (item != AddItem::KillVolume && add_template_type(item) != nullptr) return template_unavailable(s, item);
    return nullptr;
}

void add_row_tooltip(Shell& s, AddItem item) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    if (item == AddItem::ReflectionProbe && s.session().is_open() && !bake_available(s)) {
        kit::SetTooltip(kit::format("%s", bake_unavailable_reason(s).c_str()));
        return;
    }
}

void draw_add_choices(Shell& s, AddItem item, const AddPlace& place) {
    switch (item) {
        case AddItem::StockKiosk:     draw_kiosk_choices(s, place); break;
        case AddItem::AmbientSound:   draw_sound_choices(s, place); break;
        case AddItem::ObjectTemplate: draw_template_menu_items(s, clicked(place)); break;
        default: break;
    }
}

bool draw_add_row(Shell& s, AddItem item, const AddPlace& place) {
    const AddEntry& e = add_entry(item);
    const char*     reason = add_disabled_reason(s, item);
    if (e.kind == AddKind::Submenu) {
        const bool open = kit::BeginMenu(kit::label(add_menu_label(item)), kit::enabled_unless(ui::shown_text(reason)));
        add_row_tooltip(s, item);
        if (!open) return false;
        draw_add_choices(s, item, place);
        ImGui::EndMenu();
        return false;
    }
    const bool picked = kit::MenuItem(ui::shown_text(add_menu_label(item)), nullptr, false, kit::enabled_unless(ui::shown_text(reason)));
    add_row_tooltip(s, item);
    if (picked) (void)run_add(s, item, place);
    return picked;
}

static bool run_add_exact(Shell& s, AddItem item, const AddPlace& place) {
    switch (item) {
        case AddItem::Props:           show_library(s, LibraryTab::Props); return false;
        case AddItem::Kits:            show_library(s, LibraryTab::Kits); return false;
        case AddItem::Effects:         show_library(s, LibraryTab::Effects); return false;
        case AddItem::PointLight:      add_light_on_surface(s, LightKind::Point, place_point(s, place)); return true;
        case AddItem::SpotLight:       add_light_on_surface(s, LightKind::Spot, place_point(s, place)); return true;
        case AddItem::SunLight:        add_light_on_surface(s, LightKind::Directional, place_point(s, place)); return true;
        case AddItem::SpawnBlue:       return add_spawn_point(s, model::gameplay::Team::Blue, Command::AddSpawnBlue, place);
        case AddItem::SpawnOrange:     return add_spawn_point(s, model::gameplay::Team::Orange, Command::AddSpawnOrange, place);
        case AddItem::SpawnSpectators: return add_spawn_point(s, model::gameplay::Team::Spectator, Command::AddSpawnSpectator, place);
        case AddItem::SpawnSocial:     return add_spawn_point(s, model::gameplay::Team::Social, Command::AddSpawnSocial, place);
        case AddItem::TriggerVolume:   return clicked(place) ? add_volume_alias(s, "trigger", place) : add_trigger(s, place);
        case AddItem::Teleport:        return add_teleport_at(s, place);
        case AddItem::TrackPoint:      return add_track_point(s, place);
        case AddItem::Button:          request_add_button(s, place_point(s, place)); return true;
        case AddItem::SetUpGameMode:   open_game_setup(s); return false;
        case AddItem::NewScreen:
        case AddItem::ScreenStrip:
            if (const std::optional<Vec3> at = clicked(place)) screens_page_new_screen(s, trs_at(*at));
            else screens_page_new_screen(s);
            return true;
        case AddItem::SoundPoint:      return reported(s, s.controller.add_sound_point(trs_at(place_point(s, place))));
        case AddItem::ReverbZone:      return reported(s, place_reverb_zone(s, place_point(s, place)));
        case AddItem::SmoothingBox:    return add_smoothing_shape(s, false, clicked(place));
        case AddItem::SmoothingPanel:  return add_smoothing_shape(s, true, clicked(place));
        case AddItem::CullingZone:     return add_culling_zone(s, place);
        case AddItem::ReflectionProbe: return add_reflection_probe(s, place);
        case AddItem::LightStrip:      add_light_on_surface(s, LightKind::Point, place_point(s, place)); return true;
        case AddItem::Goal:            return add_from_template(s, item, place);
        case AddItem::KillVolume:      return add_volume_alias(s, "kill", place);
        case AddItem::Checkpoint:      return add_volume_alias(s, "checkpoint", place);
        case AddItem::Decal:           return add_decal(s, place);
        case AddItem::CapturePoint:
        case AddItem::PayloadCart:
        case AddItem::LaunchTubes:
        case AddItem::LaunchTubeSingle: return place_kit_by_key(s, add_kit_key(item), place_point(s, place));
        case AddItem::SlidingDoor: {
            refresh_event_registry(s);
            const auto made = ui::add_sliding_door(s.controller, ui::editor_event_registry(), trs_at(place_point(s, place)), {});
            if (made.ok()) {
                ui::g_show_path_request = made.value().back();   // the door itself; the frame stands still
                toast(s, LogLevel::Success, "The door opens when a player comes within 4 m. Click the door to change what opens it, under Movement.");
            }
            return reported(s, Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())));
        }
        case AddItem::StockKiosk:
        case AddItem::AmbientSound:
        case AddItem::ObjectTemplate:  open_add_popup(s, AddPlace{clicked(place)}); set_add_category(item); return false;
        case AddItem::Count:           break;
    }
    return false;
}

bool run_add(Shell& s, AddItem item, const AddPlace& place) {
    if (!s.session().is_open()) return false;
    // Drawn before the create, as a prop drop's is. Every row placed here is one vary_applies leaves exact (gameplay
    // objects, lights, sounds, zones, decals, kits), so no create below takes a turn or size; a variation that is
    // not the identity is said, never dropped silently.
    const PlacementVariation variation = next_variation(s, place, add_variation_row(item));
    const bool               placed = run_add_exact(s, item, place);
    if (placed && !variation_info(variation, 0).empty())
        log(s, LogLevel::Warning, std::string(add_entry(item).label) + " places as asked: Random turn and size apply to props only.");
    return placed;
}

struct NotedMenuItem {
    std::string key;
    ImVec2      centre;
    int         frame{};
};
static std::vector<NotedMenuItem> g_noted_menu_items;

void note_add_menu_item(std::string_view key) {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const NotedMenuItem noted{std::string(key), ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f), ImGui::GetFrameCount()};
    const auto at = std::ranges::find(g_noted_menu_items, key, &NotedMenuItem::key);
    if (at != g_noted_menu_items.end()) *at = noted;
    else g_noted_menu_items.push_back(noted);
}

void draw_add_menu(Shell& s, const AddPlace& place) {
    const bool open = kit::BeginMenu(kit::label(ICON_LC_PLUS "  Add"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    note_add_menu_item("add");
    if (!s.session().is_open() && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip(kit::format("%s", kNoLevel));
    if (!open) return;
    for (const AddGroup& g : add_groups()) {
        const std::span<const AddItem> items = add_group_items(g);
        const std::span<const AddRow>  registered = registered_add_rows_in(g.name);
        // A category of one row is that row, not a submenu of one.
        if (items.size() == 1 && registered.empty()) {
            if (add_row_listed(items.front())) (void)draw_add_row(s, items.front(), place);
            continue;
        }
        const bool group_open = kit::BeginMenu(kit::label(g.name.data()));
        note_add_menu_item(g.name);
        if (!group_open) continue;
        for (const AddItem item : items)
            if (add_row_listed(item)) (void)draw_add_row(s, item, place);
        for (const AddRow& row : registered) (void)draw_registered_add_row(s, row, place);
        ImGui::EndMenu();
    }
    for (const std::string& category : registered_add_categories()) {
        const bool category_open = kit::BeginMenu(kit::label(category.c_str()));
        note_add_menu_item(category);
        if (!category_open) continue;
        for (const AddRow& row : registered_add_rows_in(category)) (void)draw_registered_add_row(s, row, place);
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

const char* registered_add_disabled_reason(Shell& s, const AddRow& row) {
    if (!s.session().is_open()) return kNoLevel;
    const char* why = row.unavailable != nullptr ? row.unavailable(s) : nullptr;
    return why != nullptr && why[0] != '\0' ? why : nullptr;
}

// The place a registered row is given: the clicked point, unless --add-mutant wrong-target drops it.
static AddPlace registered_place(const AddPlace& place) {
    return g_wrong_target ? AddPlace{} : place;
}

bool run_registered_add(Shell& s, const AddRow& row, const AddPlace& place) {
    if (registered_add_disabled_reason(s, row) != nullptr) return false;
    if (row.kind == AddKind::Submenu) {
        open_add_popup(s, registered_place(place));
        set_add_category_name(row.category);
        return false;
    }
    return row.run(s, registered_place(place));
}

bool draw_registered_add_row(Shell& s, const AddRow& row, const AddPlace& place) {
    const char* reason = registered_add_disabled_reason(s, row);
    if (row.kind == AddKind::Submenu) {
        const bool open = kit::BeginMenu(kit::label(add_row_menu_label(row)), kit::enabled_unless(ui::shown_text(reason)));
        note_add_menu_item(row.key);
        if (!open) return false;
        row.submenu(s, registered_place(place));
        ImGui::EndMenu();
        return false;
    }
    const bool picked = kit::MenuItem(ui::shown_text(add_row_menu_label(row)), nullptr, false, kit::enabled_unless(ui::shown_text(reason)));
    if (picked) (void)run_registered_add(s, row, place);
    return picked;
}

}  // namespace echo::shell
