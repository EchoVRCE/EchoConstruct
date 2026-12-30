// Camera and View options, in the top right corner of the map's view.
#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <lucide_icons.h>
#include <ui/gizmo_model.hpp>
#include <ui/quest_badges.hpp>
#include <ui/scene_groups.hpp>
#include <ui/script_points_overlay.hpp>
#include <ui/shell_layout.hpp>
#include <ui/view_fov.hpp>
#include <ui/vis_preview.hpp>
#include <ui/vis_zone_gizmos.hpp>

#include "bake_ui.hpp"
#include "collision_overlay_ui.hpp"
#include "command_hooks.hpp"
#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "library_part.hpp"
#include "lighting_hooks.hpp"
#include "new_layout.hpp"
#include "opening_view.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "viewport_bookmarks.hpp"
#include "viewport_ortho.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

// ---- Commands that register themselves

enum Ext : std::size_t { Eyes, NextEyes, Ghost, Symmetry, Wireframe, Plain, Directions, Overlap, NormalLook, ScriptButtons };
constexpr std::array<std::string_view, 10> kExtIds{"view.eyes", "view.eyes_next", "view.ghost", "view.symmetry_check", "view.debug.wireframe",
                                                   "view.debug.unlit", "view.debug.normals", "view.debug.overdraw", "view.debug.off",
                                                   "view.script_placed_buttons"};

const ExtCommand* find_ext(Ext which) {
    const auto all = ext_commands();
    const auto found = std::ranges::find(all, kExtIds[which], &ExtCommand::id);
    return found != all.end() ? &*found : nullptr;
}
template <Ext E>
void run_ext(Shell& s) {
    if (const ExtCommand* command = find_ext(E)) command->run(s);
}
template <Ext E>
const char* ext_unavailable(const Shell& s) {
    static std::string why;
    const ExtCommand*  command = find_ext(E);
    why = command == nullptr ? "Not in this version" : command->unavailable != nullptr ? command->unavailable(s) : std::string();
    return why.c_str();
}
template <Ext E>
bool ext_checked(const Shell& s) {
    const ExtCommand* command = find_ext(E);
    return command != nullptr && command->checked != nullptr && command->checked(s);
}
template <Ext E>
MenuEntry ext_entry(const char* icon, const char* label, const char* tip = nullptr) {
    return {.icon = icon, .label = label, .run = run_ext<E>, .unavailable = ext_unavailable<E>, .checked = ext_checked<E>, .tip = tip};
}

// One way of drawing the map; clicked again, the map looks normal.
template <Ext E>
MenuEntry look_entry(const char* label, const char* tip = nullptr) {
    MenuEntry entry = ext_entry<E>(nullptr, label, tip);
    entry.run = [](Shell& s) { ext_checked<E>(s) ? run_ext<NormalLook>(s) : run_ext<E>(s); };
    return entry;
}

// ---- Camera

template <ViewAxis A>
void look_along(Shell& s) { set_view_axis(s, A); }
template <ViewAxis A>
bool looks_along(const Shell& s) { return view_axis(s) == A; }

template <ViewAxis A>
MenuEntry axis_entry(const char* icon, const char* label, Command id) {
    return {.icon = icon, .label = label, .run = look_along<A>, .checked = looks_along<A>, .shortcut = command_shortcut_text(id)};
}

void go_to_place(Shell& s, u64 slot) { go_to_bookmark(s, static_cast<std::size_t>(slot)); }
void rename_place(Shell& s, std::size_t slot, const std::string& name) {
    const Status renamed = ui::rename_bookmark(s.controller, slot, name);
    if (!renamed.ok() && !renamed.diagnostics().empty()) message(s, renamed.diagnostics().front().message);
}
std::string refuse_place_name(Shell&, const std::string& name) {
    return name.find_first_not_of(' ') == std::string::npos ? "Type a name, such as Blue goal." : "";
}

void save_place(Shell& s, u64 item) {
    const std::size_t slot = static_cast<std::size_t>(item);
    ask(s, {.title = "Save this place", .text = "Camera lists it by this name.", .yes = "Save", .name = "Place " + std::to_string(slot + 1), .refuse = refuse_place_name,
            .on_yes = [slot](Shell& shell, const std::string& name) {
                bookmark_view(shell, slot);
                rename_place(shell, slot, name);
            }});
}

void ask_place_name(Shell& s, u64 item) {
    const std::size_t slot = static_cast<std::size_t>(item);
    ask(s, {.title = "Rename a saved place", .yes = "Rename", .name = ui::scene_data(s.controller).bookmarks[slot].name, .refuse = refuse_place_name,
            .on_yes = [slot](Shell& shell, const std::string& name) { rename_place(shell, slot, name); }});
}

void pick_place_to_rename(Shell& s) {
    ChooseSpec  list{.title = "Rename which place?"};
    const auto& places = ui::scene_data(s.controller).bookmarks;
    for (std::size_t slot = 0; slot < places.size(); ++slot) {
        if (places[slot].set) list.rows.push_back({slot, places[slot].name, {}, ICON_LC_BOOKMARK});
    }
    if (list.rows.size() == 1) return ask_place_name(s, list.rows.front().key);
    list.on_pick = ask_place_name;
    choose(s, std::move(list));
}
const char* no_free_place(const Shell&) { return "All nine places are used. Ctrl+1 to Ctrl+9 saves over one of them."; }

// ---- Rows with a slider

constexpr float kSliderWidth = 170;

// Icons follow the slider while it is dragged; the settings are written once it is let go.
void draw_icon_scale(Shell& s, f32 Settings::*which, const char* id, const NumberSpec& percent) {
    static f32 Settings::*dragged = nullptr;
    static f32            before = 0;
    f32&                  now = s.settings.*which;
    const double          shown = static_cast<double>(dragged == which ? before : now) * 100;
    NumberEdit            edit;
    const bool            done = slider_field(kit::label(id), shown, percent, edit);
    const FieldState      state = field_state();
    if (state == FieldState::Idle) return;
    if (state == FieldState::Preview && dragged != which) {
        dragged = which;
        before = now;
    }
    now = static_cast<f32>((state == FieldState::Cancelled ? shown : edit.on(shown)) / 100);
    if (state != FieldState::Preview) dragged = nullptr;
    if (done) set_gizmo_scale(s, s.settings.gizmo_size, s.settings.gizmo_distance);
}
void icon_size_field(Shell& s) { draw_icon_scale(s, &Settings::gizmo_size, "##icon_size", {.min = 75, .max = 150, .unit = "%", .decimals = 0}); }
void icon_distance_field(Shell& s) { draw_icon_scale(s, &Settings::gizmo_distance, "##icon_distance", {.min = 50, .max = 400, .unit = "%", .decimals = 0}); }

void field_of_view_field(Shell&) {
    const double shown = ui::viewport_fov_deg();
    NumberEdit   edit;
    if (slider_field(kit::label("##fov"), shown, {.min = ui::kViewFovMinDeg, .max = ui::kViewFovMaxDeg, .unit = "\xc2\xb0", .decimals = 0}, edit))
        ui::set_viewport_fov_deg(static_cast<f32>(edit.on(shown)));
}

void camera_entries(Shell& s, std::vector<MenuEntry>& out) {
    if (!s.session().is_open()) return;
    out.push_back(axis_entry<ViewAxis::Perspective>(ICON_LC_BOX, "Normal", Command::ViewPerspective));
    out.push_back(axis_entry<ViewAxis::Top>(nullptr, "From the top", Command::ViewTop));
    out.push_back(axis_entry<ViewAxis::Front>(nullptr, "From the front", Command::ViewFront));
    out.push_back(axis_entry<ViewAxis::Side>(nullptr, "From the side", Command::ViewSide));
    out.push_back({});
    out.push_back({.icon = ICON_LC_FOCUS, .label = "Go to what is selected", .run = frame_selection,
                   .shortcut = command_shortcut_text(Command::FrameSelection)});
    out.push_back(ext_entry<Eyes>(ICON_LC_PERSON_STANDING, "See it as a player", "view.camera.eyes"));
    if (ext_checked<Eyes>(s)) out.push_back({.label = "Next spawn point", .run = run_ext<NextEyes>, .unavailable = ext_unavailable<NextEyes>});
    out.push_back({.icon = ICON_LC_TELESCOPE, .label = "Field of view", .run = [](Shell&) { open_dropdown("view.camera"); }, .tip = "view.camera.fov", .field = field_of_view_field, .field_width = kSliderWidth});
    out.push_back({});
    const auto& places = ui::scene_data(s.controller).bookmarks;
    const auto  free = std::ranges::find(places, false, &ui::CameraBookmark::set);
    out.push_back({.icon = ICON_LC_BOOKMARK_PLUS, .label = "Save this place...", .unavailable = free == places.end() ? no_free_place : nullptr,
                   .tip = "view.camera.save", .run_item = save_place, .item = static_cast<u64>(free - places.begin())});
    static constexpr std::array<const char*, ui::kBookmarkSlots> kKeys{"1", "2", "3", "4", "5", "6", "7", "8", "9"};
    for (std::size_t slot = 0; slot < places.size(); ++slot) {
        if (places[slot].set) out.push_back({.label = places[slot].name, .shortcut = kKeys[slot], .run_item = go_to_place, .item = slot});
    }
    if (std::ranges::any_of(places, &ui::CameraBookmark::set)) out.push_back({.icon = ICON_LC_PENCIL, .label = "Rename a saved place...", .run = pick_place_to_rename});
}

// ---- View options

const char* only_outside_game_view(const Shell& s) { return in_game_view(s) ? "Turn off Exactly as in the game first" : nullptr; }

template <ViewMode M>
bool in_mode(const Shell& s) { return s.settings.view_mode == M; }
template <ViewMode M>
void toggle_mode(Shell& s) { set_view_mode(s, in_mode<M>(s) ? ViewMode::Editor : M); }

constexpr u32 bit(ui::GizmoCategory category) { return 1u << static_cast<u32>(category); }
constexpr u32 kOtherIcons = bit(ui::GizmoCategory::Logic) | bit(ui::GizmoCategory::Navigation) | bit(ui::GizmoCategory::Helpers) | bit(ui::GizmoCategory::Other);

template <u32 Bits>
bool icons_on(const Shell& s) { return (s.settings.gizmo_categories & Bits) != 0; }
template <u32 Bits>
void toggle_icons(Shell& s) {
    set_gizmo_categories(s, icons_on<Bits>(s) ? s.settings.gizmo_categories & ~Bits : s.settings.gizmo_categories | Bits);
}

bool culled_shown(const Shell&) { return ui::vis_preview_settings().display != ui::VisPreviewDisplay::Off; }
void toggle_culled(Shell&) {
    ui::VisPreviewSettings settings = ui::vis_preview_settings();
    settings.display = settings.display == ui::VisPreviewDisplay::Off ? ui::VisPreviewDisplay::Ghost : ui::VisPreviewDisplay::Off;
    if (settings.display == ui::VisPreviewDisplay::Off) settings.pinned.reset();
    ui::set_vis_preview_settings(settings);
}

template <ui::VisPreviewDisplay D>
bool culled_shown_as(const Shell&) { return ui::vis_preview_settings().display == D; }
template <ui::VisPreviewDisplay D>
bool from_zone_as(const Shell& s) { return culled_shown_as<D>(s) && ui::vis_preview_settings().pinned.has_value(); }
template <ui::VisPreviewDisplay D>
void show_culled_as(Shell&) {
    ui::VisPreviewSettings settings = ui::vis_preview_settings();
    settings.display = D;
    ui::set_vis_preview_settings(settings);
}

template <u32 Layer>
bool layer_on(const Shell& s) { return (s.settings.view_layers & Layer) != 0; }
template <u32 Layer>
void toggle_layer(Shell& s) { set_view_layer(s, Layer, !layer_on<Layer>(s)); }

bool finished_only(const Shell&) { return !baked_only_preview_shown(); }

bool icons_named(const Shell& s) { return s.settings.gizmo_labels == GizmoLabels::All; }

template <u32 Layer>
bool zone_layer_on(const Shell& s) { return (s.settings.zone_layers & Layer) != 0; }
template <u32 Layer>
void toggle_zone_layer(Shell& s) {
    s.settings.zone_layers ^= Layer;
    save_settings(s);
    redraw_viewport(s);
}

template <auto Shown, auto Show>
void flip(Shell& s) {
    Show(!Shown());
    redraw_viewport(s);
}
template <auto Shown>
bool is_shown(const Shell&) { return Shown(); }

bool g_speed_shown = false;

// In the map's bottom left corner, for as long as it is ticked.
void draw_speed(const Shell& s, ImVec2 min, ImVec2 max) {
    const double triangles = static_cast<double>(triangles_drawn(s));
    const bool   millions = triangles >= 1e6;
    char         text[96];
    std::snprintf(text, sizeof text, "%.1f ms a frame, %.*f %s triangles", static_cast<double>(s.frame_ms), millions ? 1 : 0, triangles / (millions ? 1e6 : 1e3),
                  millions ? "million" : "thousand");
    const ImVec2 size = ImGui::CalcTextSize(text), pad(px(8), px(4));
    const ImVec2 at(min.x + px(10), max.y - px(10) - size.y - pad.y * 2);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + size.x + pad.x * 2, at.y + size.y + pad.y * 2), (tok::bg_base & 0x00FFFFFF) | 0xC0000000, px(4));
    kit::AddText(draw, ImVec2(at.x + pad.x, at.y + pad.y), tok::text, kit::gated_text(text));
}

void view_entries(Shell&, std::vector<MenuEntry>& out) {
    const auto toggle = [&out](const char* label, void (*run)(Shell&), bool (*checked)(const Shell&), const char* tip = nullptr) {
        out.push_back({.label = label, .run = run, .unavailable = only_outside_game_view, .checked = checked, .tip = tip});
    };
    out.push_back({.icon = ICON_LC_GAMEPAD_2, .label = "Exactly as in the game", .run = toggle_mode<ViewMode::InGame>, .checked = in_mode<ViewMode::InGame>,
                   .tip = "view.options.in_game"});
    out.push_back({});
    out.push_back({.label = "Show"});
    toggle("Grid", [](Shell& s) { show_grid(s, !grid_shown()); }, [](const Shell&) { return grid_shown(); });
    toggle("Backdrop", [](Shell& s) { set_backdrop_shown(s, !s.settings.show_backdrop); }, [](const Shell& s) { return s.settings.show_backdrop; });
    toggle("Fog and glow", [](Shell& s) { set_light_shafts_shown(s, !s.settings.show_light_shafts); }, [](const Shell& s) { return s.settings.show_light_shafts; });
    toggle("Game screens", [](Shell& s) { set_game_ui(s, !s.settings.game_ui); }, [](const Shell& s) { return game_ui_on(s); }, "view.options.screens");
    toggle("Things the game keeps hidden", toggle_mode<ViewMode::Everything>, in_mode<ViewMode::Everything>, "view.options.everything");
    toggle("Cubes for things with no model", toggle_layer<render::kViewMarkerCubes>, layer_on<render::kViewMarkerCubes>, "view.options.cubes");
    toggle("The level's outer box", toggle_layer<render::kViewBounds>, layer_on<render::kViewBounds>, "view.options.outer_box");
    toggle("Dim the other levels", [](Shell& s) { set_layers_dimmed(s, !s.settings.dim_layers); }, [](const Shell& s) { return s.settings.dim_layers; }, "view.options.dim_levels");
    out.push_back({});
    out.push_back({.label = "Areas"});
    toggle("Zones", [](Shell& s) { set_all_zones(s, !s.settings.all_zones); }, [](const Shell& s) { return s.settings.all_zones; }, "view.options.zones");
    toggle("Handles on every zone", [](Shell& s) { s.show_volumes = !s.show_volumes; }, [](const Shell& s) { return s.show_volumes; }, "view.options.zone_handles");
    toggle("Lighting areas", toggle_zone_layer<render::kViewLightingVolumes>, zone_layer_on<render::kViewLightingVolumes>, "view.options.lighting_areas");
    toggle("Reflection points", toggle_zone_layer<render::kViewReflectionProbes>, zone_layer_on<render::kViewReflectionProbes>, "view.options.reflection_points");
    toggle("Light beam boxes", toggle_zone_layer<render::kViewVolumetricLights>, zone_layer_on<render::kViewVolumetricLights>, "view.options.light_beams");
    toggle("Visibility zones", flip<ui::vis_zones_visible, ui::set_vis_zones_visible>, is_shown<ui::vis_zones_visible>, "view.options.visibility_zones");
    toggle("Script points", flip<ui::script_points_visible, ui::set_script_points_visible>, is_shown<ui::script_points_visible>, "view.options.script_points");
    out.push_back(ext_entry<ScriptButtons>(nullptr, "Script-placed buttons", "view.options.script_buttons"));
    out.push_back({.label = "Icons of", .new_column = true});
    toggle("Lights", toggle_icons<bit(ui::GizmoCategory::Lights)>, icons_on<bit(ui::GizmoCategory::Lights)>);
    toggle("Spawn points and goals", toggle_icons<bit(ui::GizmoCategory::Gameplay)>, icons_on<bit(ui::GizmoCategory::Gameplay)>);
    toggle("Sounds", toggle_icons<bit(ui::GizmoCategory::Sound)>, icons_on<bit(ui::GizmoCategory::Sound)>);
    toggle("Screens", toggle_icons<bit(ui::GizmoCategory::Ui)>, icons_on<bit(ui::GizmoCategory::Ui)>);
    toggle("Areas", toggle_icons<bit(ui::GizmoCategory::Volumes)>, icons_on<bit(ui::GizmoCategory::Volumes)>);
    toggle("Cameras", toggle_icons<bit(ui::GizmoCategory::Cameras)>, icons_on<bit(ui::GizmoCategory::Cameras)>);
    toggle("Effects", toggle_icons<bit(ui::GizmoCategory::Effects)>, icons_on<bit(ui::GizmoCategory::Effects)>);
    toggle("Decals", toggle_icons<bit(ui::GizmoCategory::Decals)>, icons_on<bit(ui::GizmoCategory::Decals)>);
    toggle("Scripts and the rest", toggle_icons<kOtherIcons>, icons_on<kOtherIcons>, "view.options.other_icons");
    out.push_back({});
    out.push_back({.label = "How icons look"});
    toggle("All icons", [](Shell& s) { set_all_icons(s, !s.settings.all_icons); }, [](const Shell& s) { return s.settings.all_icons; }, "view.options.icons");
    toggle("Names on icons", [](Shell& s) { set_gizmo_labels(s, icons_named(s) ? GizmoLabels::HoverAndSelection : GizmoLabels::All); }, icons_named);
    out.push_back({.label = "Icon size", .run = [](Shell&) { open_dropdown("view.options"); }, .tip = "view.options.icon_size", .field = icon_size_field, .field_width = kSliderWidth});
    out.push_back({.label = "Icon distance", .run = [](Shell&) { open_dropdown("view.options"); }, .tip = "view.options.icon_distance", .field = icon_distance_field, .field_width = kSliderWidth});
    out.push_back({.label = "Check", .new_column = true});
    toggle("Speed and triangles", [](Shell&) { g_speed_shown = !g_speed_shown; }, [](const Shell&) { return g_speed_shown; }, "view.options.speed");
    toggle("What is solid", [](Shell&) { set_collision_view(!collision_view_shown()); }, [](const Shell&) { return collision_view_shown(); }, "view.options.solid");
    toggle("What can be grabbed", [](Shell&) { set_grab_view(!grab_view_shown()); }, [](const Shell&) { return grab_view_shown(); }, "view.options.grab");
    toggle("Where lighting is unfinished", [](Shell&) { toggle_stale_hatch(); }, [](const Shell&) { return stale_hatch_shown(); }, "view.options.unfinished");
    toggle("What players can't see from here", toggle_culled, culled_shown, "view.options.culled");
    toggle("Quest dots", [](Shell& s) { ui::set_quest_dots_shown(!ui::quest_dots_shown()), save_settings(s); }, [](const Shell&) { return ui::quest_dots_shown(); },
           "view.options.quest_dots");
    out.push_back(ext_entry<Symmetry>(nullptr, "Both sides match", "view.options.symmetry"));
    out.push_back(ext_entry<Ghost>(nullptr, "How tall a player is", "view.options.ghost"));
    out.push_back({});
    out.push_back({.label = "Draw the map as"});
    out.push_back(look_entry<Wireframe>("Wireframe"));
    out.push_back(look_entry<Plain>("Plain, with no lighting"));
    out.push_back(look_entry<Directions>("Which way surfaces face"));
    out.push_back(look_entry<Overlap>("Where things overlap", "view.options.overlap"));
    toggle("Finished lights only", [](Shell& s) { set_baked_only_preview_shown(s, !baked_only_preview_shown()); }, finished_only, "view.options.finished_only");
    out.push_back({});
    out.push_back({.label = "Reset layout", .run = [](Shell&) { reset_layout(); }, .tip = "view.options.reset"});
}

// ---- The banner of a view that isn't the normal one

struct OddView {
    const char* text;
    bool        (*on)(const Shell&);
    void        (*leave)(Shell&);
    const char* other_label = "";
    void        (*other)(Shell&) = nullptr;
};
constexpr OddView kOddViews[] = {
    {"You are looking through a player's eyes.", ext_checked<Eyes>, run_ext<Eyes>},
    {"This is wireframe.", ext_checked<Wireframe>, run_ext<NormalLook>},
    {"The map is drawn with no lighting.", ext_checked<Plain>, run_ext<NormalLook>},
    {"The colours show which way surfaces face.", ext_checked<Directions>, run_ext<NormalLook>},
    {"Bright spots have many things on top of each other.", ext_checked<Overlap>, run_ext<NormalLook>},
    {"This is exactly what players see. Nothing can be moved here.", in_mode<ViewMode::InGame>, toggle_mode<ViewMode::InGame>},
    {"Dim, blue objects can't be seen from the zone you chose.", from_zone_as<ui::VisPreviewDisplay::Ghost>, toggle_culled, "Hide them",
     show_culled_as<ui::VisPreviewDisplay::Hide>},
    {"What can't be seen from the zone you chose is hidden.", from_zone_as<ui::VisPreviewDisplay::Hide>, toggle_culled, "Show them dim",
     show_culled_as<ui::VisPreviewDisplay::Ghost>},
    {"Dim, blue objects can't be seen by a player standing here.", culled_shown_as<ui::VisPreviewDisplay::Ghost>, toggle_culled, "Hide them",
     show_culled_as<ui::VisPreviewDisplay::Hide>},
    {"What a player standing here can't see is hidden.", culled_shown_as<ui::VisPreviewDisplay::Hide>, toggle_culled, "Show them dim",
     show_culled_as<ui::VisPreviewDisplay::Ghost>},
    {"The colours show what is solid.", [](const Shell&) { return collision_view_shown(); }, [](Shell&) { set_collision_view(false); }},
    {"The colours show what can be grabbed.", [](const Shell&) { return grab_view_shown(); }, [](Shell&) { set_grab_view(false); }},
    {"Only finished lights are shown.", finished_only, [](Shell& s) { set_baked_only_preview_shown(s, true); }},
};

float menu_width(const char* label) { return ImGui::CalcTextSize(label).x + px(55); }   // as draw_menu_button makes it

}  // namespace

void draw_view_menus(Shell& s, ImVec2 min, ImVec2 max) {
    constexpr const char* kCamera = "Camera";
    constexpr const char* kOptions = "View options";
    const float           left = max.x - px(10) - menu_width(kOptions) - px(6) - menu_width(kCamera);
    ImGui::SetCursorScreenPos(ImVec2(std::max(left, min.x), min.y + px(10)));
    draw_menu_button(s, "view.camera", ICON_LC_VIDEO, kCamera, camera_entries);
    ImGui::SameLine(0.f, px(6));
    draw_menu_button(s, "view.options", ICON_LC_SLIDERS_HORIZONTAL, kOptions, view_entries);
    if (g_speed_shown && s.session().is_open()) draw_speed(s, min, max);
}

void follow_view_banner(Shell& s) {
    static const OddView* shown = nullptr;
    static bool           library_had_it = false;
    // The Library's "Click in the map to place it" uses the same banner and clears it when it is done.
    if (library_placing()) {
        library_had_it = true;
        return;
    }
    const OddView* now = nullptr;
    if (s.session().is_open()) {
        const auto found = std::ranges::find_if(kOddViews, [&s](const OddView& view) { return view.on(s); });
        if (found != std::end(kOddViews)) now = &*found;
    }
    if (now == shown && !library_had_it) return;
    shown = now;
    library_had_it = false;
    if (now != nullptr) set_view_banner(s, now->text, "Back to normal", now->leave, now->other_label, now->other);
    else set_view_banner(s, {}, {}, nullptr);
}

}  // namespace echo::shell
