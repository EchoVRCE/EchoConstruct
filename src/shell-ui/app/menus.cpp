#include "scene_presets.hpp"
#include "viewport_bookmarks.hpp"
#include "sound_zones_card.hpp"
#include "custom_sounds_panel.hpp"
#include "add_catalog.hpp"
#include "command_hooks.hpp"
#include "frame_hooks.hpp"
#include "prefs_hooks.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include <ui/app_jobs.hpp>
#include <ui/map_cost_window.hpp>
#include <ui/quest_library.hpp>
#include <ui/view_fov.hpp>
#include <algorithm>
#include <array>
#include <echo/foundation/primitives.hpp>
#include <chrono>
#include <cstdio>
#include <future>
#include <optional>
#include <string>
#include <vector>
#include <ui/payload_track.hpp>
#include <ui/share_info.hpp>

#include "agent_server.hpp"
#include "arrange_menu.hpp"
#include "validation_panel.hpp"
#include "commands.hpp"
#include "edit_gate.hpp"
#include "find_replace.hpp"
#include "help_diagnostics.hpp"
#include "lighting_hooks.hpp"
#include "placement_vary.hpp"
#include "shortcuts_sheet.hpp"
#include "undo_selection.hpp"
#include "versions.hpp"
#include <ui/quest_badges.hpp>
#include <ui/screen_edits.hpp>
#include <ui/shell_layout.hpp>
#include <ui/user_templates.hpp>
#include <ui/view_hide.hpp>
#include <ui/v02_copy.hpp>

#include "collision_overlay_ui.hpp"

#include "bake_ui.hpp"
#include "dock_layout.hpp"
#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "new_layout.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "ui_kit.hpp"
#include "ui_test_hooks.hpp"
#include "v02_copy_test_hooks.hpp"
#include "viewport_tools.hpp"
#include <ui/vis_zone_gizmos.hpp>
#include "volumetric_light_ui.hpp"
#include <ui/audio_parts.hpp>
#include "scene_part.hpp"
#include "gamemode_page.hpp"
#include "screens_page.hpp"
#include "select_similar.hpp"
#include "selection_drag.hpp"
#include "user_hidden.hpp"
#include "viewport_ortho.hpp"

namespace echo::shell {
namespace {

constexpr const char* kViewportMenu = "##viewport_menu";
std::optional<Vec3>   g_context_surface;   // under the right click that opened the viewport menu
std::optional<ui::SurfaceHit> g_context_hit;   // the same click's surface and normal; none on the sky
std::string           g_menus6_mutant;
constexpr const char* kSaveTemplatePopup = "##menu_save_template";
std::array<char, 96>  g_template_name{};
bool                  g_template_popup_requested = false;
constexpr const char* kSaveVersionPopup = "##menu_save_version";
std::array<char, 96>  g_version_label{};
bool                  g_version_popup_requested = false;
constexpr const char* kSaveV02CopyPopup = "Save a copy for EchoConstruct 0.2";
std::array<char, 1024> g_v02_folder{};
bool                  g_v02_popup_requested = false;
bool                  g_v02_checked = false;
bool                  g_v02_asks_replace = false;
Status                g_v02_check;
ui::V02CopyReport     g_v02_report;
V02CopyPopupProbe     g_v02_probe;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Info) continue;
        log(s, log_level(d), d.message);
    }
}

bool selection_locked(const Shell& s) {
    const auto actors = s.controller.selection().actors();
    return std::any_of(actors.begin(), actors.end(), [&](ActorId id) { return move_blocked(s, id); })
        || std::ranges::any_of(s.controller.selection().lights(), [&](LightId id) { return is_locked(s, id); });
}

void select_all(Shell& s) {
    if (new_layout()) {
        std::vector<ActorId> actors;
        std::vector<LightId> lights;
        for (const model::Actor& actor : s.session().document().actors) actors.push_back(actor.id);
        const ui::BakeHelpers helpers(s.session().derived_light_tags());
        for (const model::SceneLight& light : s.session().document().lights)
            if (!is_hidden(s, light.id) && !is_locked(s, light.id) && !helpers.contains(light)) lights.push_back(light.id);
        return s.controller.select_box(ui::selectable_actors(s.controller, actors).ids, lights, ui::SelectMode::Replace);
    }
    std::vector<ActorId> visible;
    for (const model::Actor& actor : s.session().document().actors) {
        if (!actor_hidden(s, actor.id)) visible.push_back(actor.id);
    }
    s.controller.select(visible, ui::SelectMode::Replace);
}

void paste(Shell& s) {
    const std::size_t steps = s.session().is_open() ? s.session().commands().undo_depth() : 0;
    const Status      status = s.controller.paste();
    const bool        pending = std::ranges::any_of(status.diagnostics(), [](const Diagnostic& d) { return d.code == "UI.PASTE.CONTENT_PENDING"; });
    if (pending && queue_paste(s)) return log(s, LogLevel::Info, "Reading the level of the copied objects. They are pasted as soon as it's done.");
    report(s, status);
    if (!new_layout() || !status.ok() || !s.session().is_open() || s.session().commands().undo_depth() == steps) return;
    const auto        told = std::ranges::find(status.diagnostics(), Severity::Info, &Diagnostic::severity);
    const std::string note = ui::copy_note(status.diagnostics());
    if (!note.empty()) return message(s, "Copied in the same place. Drag it to move it. " + note);
    message(s, told != status.diagnostics().end() ? told->message : "Copied in the same place. Drag it to move it.");
}

// Undo and Redo name what they would change, as Unity's and Unreal's do.
std::string menu_label(Shell& s, const CommandInfo& info) {
    std::string label = info.label;
    if (info.id == Command::Undo || info.id == Command::Redo) {
        const std::string next = info.id == Command::Redo ? s.controller.redo_label()
                                 : prop_is_last_edit(s)   ? "placing the prop"
                                                          : s.controller.undo_label();
        if (!next.empty()) label += " " + next;
    }
    return label;
}

void menu_command(Shell& s, Command id) {
    const CommandInfo& info = command_info(id);
    const std::string  text = std::string(info.icon) + "  " + menu_label(s, info);
    const bool         checked = (id == Command::ShowVolumes && (s.settings.view_layers & render::kViewBounds) != 0)
                         || (id == Command::ShowStaleLighting && stale_hatch_shown())
                         || (id == Command::ViewTop && view_axis(s) == ViewAxis::Top)
                         || (id == Command::ViewFront && view_axis(s) == ViewAxis::Front)
                         || (id == Command::ViewSide && view_axis(s) == ViewAxis::Side)
                         || (id == Command::ViewPerspective && view_axis(s) == ViewAxis::Perspective)
                         || (id == Command::FaceMode && face_mode(s))
                         || (id == Command::PreviewBakedOnly && baked_only_preview_shown());
    const bool enabled = command_enabled(s, id);
    const std::string off_state = enabled ? std::string() : command_state_reason(s, id);
    if (id == Command::SolveLighting) {
        const std::string blocked = solve_lighting_blocked_reason(s);
        if (UserIntent intent = kit::ActionMenuItem(ui::shown_text(text.c_str()), ui::shown_text(blocked.empty() ? nullptr : blocked.c_str()))) run_command(s, id, intent);
    } else if (kit::MenuItem(kit::label(text.c_str()), kit::opt_text(command_shortcut_text(id)), checked,
                                    kit::EnabledIf{enabled, "why.menu.command_off", ui::shown_text(enabled ? nullptr : command_off_reason(s, id, off_state.c_str()))})) {
        run_command(s, id);
    }
    if (id == Command::FitReflectionProbes) probe_click_targets().file_fit = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    if (id == Command::SolveLighting) probe_click_targets().file_solve_lighting = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    if (id == Command::StopLightingSolve) probe_click_targets().file_stop_lighting = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    const char* gated = enabled ? nullptr : command_off_reason(s, id);
    const std::string idle = enabled || gated != nullptr ? std::string() : command_state_reason(s, id);
    if (gated == nullptr && idle.empty()) item_tooltip(info.text_key);
    else if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip(kit::format("%s", gated != nullptr ? gated : idle.c_str()));
    quest_badge_after_item(info.text_key);
    if (id == Command::Undo) {
        if (const std::string notice = s.controller.undo_unavailable_notice(); !notice.empty()) kit::TextDisabled(kit::format("%s", notice.c_str()));
    }
}

void draw_quest_open_progress(Shell& s) {
    constexpr const char* kTitle = "Opening Quest level";
    ui::QuestLibrary&                                   library  = s.controller.quest_library();
    const std::optional<ui::QuestLibrary::OpenProgress> progress = library.open_progress();
    if (progress && !ImGui::IsPopupOpen(kTitle)) ImGui::OpenPopup(kTitle);
    if (!kit::BeginPopupModal(kit::label(kTitle), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) return;
    if (!progress) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    kit::TextUnformatted(kit::text(progress->level.c_str()));
    const ImVec2 bar(360.0f, 0.0f);
    if (progress->textures_total == 0) {
        kit::ProgressBar(0.0f, bar, "Planning the level's files...");
    } else {
        const std::string counted = std::to_string(progress->textures_done) + " / " + std::to_string(progress->textures_total) + " textures";
        kit::ProgressBar(float(progress->textures_done) / float(progress->textures_total), bar, kit::opt_text(counted.c_str()));
    }
    kit::TextDisabled("The first open converts the level's textures; later opens reuse them.");
    if (progress->cancelling) kit::TextUnformatted("Cancelling after the textures in progress...");
    else if (kit::Button("Cancel")) library.cancel_open();
    ImGui::EndPopup();
}

// The Quest library is the controller's, so a source or an open the assistant asks for (quest.source.set,
// quest.level.open) is kept and run here as the menu's own.
void poll_quest_library(Shell& s) {
    ui::QuestLibrary& library = s.controller.quest_library();
    if (!library.packages().empty() && library.packages() != s.settings.quest_packages) {
        s.settings.quest_packages = library.packages();
        save_settings(s);
    }
    if (const std::optional<std::string> level = library.take_open_request()) open_quest_level(s, *level);
    if (const std::optional<Status> opened = ui::poll_library_quest_open(s.controller)) report_quest_open(s, *opened);
    ui::follow_library_texture_encode(s.controller);
    // Kept across frames, so a frame with nothing finished allocates nothing.
    static std::vector<render::TextureUpload> swaps;
    library.take_texture_swaps(swaps);
    if (!swaps.empty() && s.renderer) {
        s.renderer->replace_textures(swaps);
        swaps.clear();
    }
    draw_quest_open_progress(s);
}

void draw_quest_level_menu(Shell& s) {
    ui::QuestLibrary& library = s.controller.quest_library();
    const auto report_source = [&](const Status& status) {
        for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), "Quest data: " + d.message);
    };
    static std::filesystem::path restored;   // the saved folder is opened once, the first time the menu is shown
    if (!library.source() && !s.settings.quest_packages.empty() && restored != s.settings.quest_packages) {
        restored = s.settings.quest_packages;
        report_source(library.set_source(restored, s.settings.corpus));
    }
    if (!kit::BeginMenu(kit::label(ICON_LC_HEADSET "  Open Quest Level"))) return;
    if (kit::MenuItem(kit::label("Choose the Quest data folder..."))) {
        if (const std::filesystem::path chosen = pick_folder(library.packages()); !chosen.empty()) {
            report_source(library.set_source(chosen, s.settings.corpus));
        }
    }
    if (library.source()) kit::TextDisabled(kit::format("%s", echo::path_utf8(library.packages()).c_str()));
    else kit::TextDisabled("Choose the folder that holds the Quest game's packages.");
    if (!library.levels().empty()) ImGui::Separator();
    for (const ui::QuestLevel& level : library.levels()) {
        const bool opens = level.unavailable_reason.empty();
        if (kit::MenuItem(kit::label(level.quest_name.c_str()), nullptr, false, kit::enabled_unless(ui::shown_text(level.unavailable_reason)))) open_quest_level(s, level.quest_name);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
            const std::string twin = level.pc_twin.empty() ? std::string("No PC twin") : "PC twin: " + level.pc_twin;
            kit::SetTooltip(kit::format("%s%s%s", twin.c_str(), opens ? "" : "\n", level.unavailable_reason.c_str()));
        }
    }
    ImGui::EndMenu();
}

void draw_file_menu(Shell& s) {
    menu_command(s, Command::NewFromTemplate);
    if (kit::BeginMenu(kit::label(ICON_LC_MAP "  Open Level"))) {
        if (s.levels.empty()) kit::TextDisabled(kit::format("%s", ui_text("menu.file.open_level.none")));
        const std::vector<ui::LevelMenuRow> rows = ui::level_menu_rows(s.levels);
        bool greyed_started = false;
        for (const ui::LevelMenuRow& row : rows) {
            const bool opens = row.unavailable.empty();
            if (!opens && !greyed_started) {
                ImGui::Separator();
                greyed_started = true;
            }
            if (kit::MenuItem(kit::label(row.label.c_str()), nullptr, false, kit::EnabledIf{opens, nullptr, ui::shown_text(row.unavailable)})) open_level(s, row.stem);
        }
        if (const std::string_view note = ui::level_menu_note(rows); !note.empty()) {
            kit::TextDisabled(kit::format("%.*s", static_cast<int>(note.size()), note.data()));
        }
        ImGui::EndMenu();
    }
    item_tooltip("menu.file.open_level");
    draw_quest_level_menu(s);
    menu_command(s, Command::OpenProject);
    if (kit::BeginMenu(kit::label(ICON_LC_HISTORY "  Open Recent"), kit::EnabledIf{!s.settings.recent.empty(), "why.menu.no_recent"})) {
        for (const std::filesystem::path& recent : s.settings.recent) {
            const bool present = std::filesystem::exists(recent);
            if (kit::MenuItem(kit::label(echo::path_utf8(recent.filename()).c_str()), nullptr, false, kit::EnabledIf{present, "why.menu.recent_missing"})) {
                const std::filesystem::path chosen = recent;   // opening reorders the list
                open_project(s, chosen);
                break;
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
                kit::SetTooltip(kit::format("%s%s", echo::path_utf8(recent).c_str(), present ? "" : "\n(the file is gone)"));
            }
        }
        ImGui::Separator();
        if (kit::MenuItem(kit::label(ICON_LC_ERASER "  Clear Recent"))) s.settings.recent.clear();
        ImGui::EndMenu();
    }
    item_tooltip("menu.file.recent");
    ImGui::Separator();
    if (kit::MenuItem(kit::label(ICON_LC_IMPORT "  Import Model..."), nullptr, false, kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) {
        open_import_dialog(s);
    }
    item_tooltip("menu.file.import_model");
    ImGui::Separator();
    menu_command(s, Command::Save);
    menu_command(s, Command::SaveAs);
    menu_command(s, Command::SaveAsTemplate);
    menu_command(s, Command::SaveVersion);
    if (kit::MenuItem(kit::label("Save a copy for EchoConstruct 0.2..."), nullptr, false, kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) request_save_v02_copy();
    menu_command(s, Command::Versions);
    ImGui::Separator();
    if (bake_offered(s)) {
        menu_command(s, Command::BakeLighting);
        menu_command(s, Command::BakeLightingPreview);
        menu_command(s, Command::FitReflectionProbes);
        menu_command(s, Command::SolveLighting);
        menu_command(s, Command::StopLightingSolve);
    }
    menu_command(s, Command::Export);
    menu_command(s, Command::Play);
    ImGui::Separator();
    menu_command(s, Command::Exit);
}

void draw_edit_menu(Shell& s) {
    menu_command(s, Command::Undo);
    menu_command(s, Command::Redo);
    ImGui::Separator();
    draw_edit_context_items(s);
    ImGui::Separator();
    draw_add_light_menu(s, std::nullopt);
    draw_add_smoothing_menu(s);
    ImGui::Separator();
    menu_command(s, Command::SelectAll);
    menu_command(s, Command::SelectSimilar);
    menu_command(s, Command::Deselect);
    ImGui::Separator();
    menu_command(s, Command::FindReplace);
    menu_command(s, Command::FaceMode);
    ImGui::Separator();
    draw_scene_group_items(s);
}

// Hide, Show only selected, Show all and Lock: the View menu's and the viewport right-click's.
void draw_hide_items(Shell& s) {
    for (Command id : {Command::HideSelection, Command::IsolateSelection, Command::ShowAll, Command::LockSelection}) menu_command(s, id);
    if (const char* why = hide_unavailable_reason(s); why != nullptr && hidden_count(s) == 0) kit::TextDisabled(kit::format("%s", why));
}

void draw_view_menu(Shell& s) {
    for (const PanelToggle& panel : panel_toggles()) kit::MenuItem(kit::label(panel.title), nullptr, panel.open);
    ImGui::Separator();
    menu_command(s, Command::FrameSelection);
    for (Command id : {Command::ViewPerspective, Command::ViewTop, Command::ViewFront, Command::ViewSide}) menu_command(s, id);
    ImGui::Separator();
    draw_hide_items(s);
    ImGui::Separator();
    draw_camera_bookmarks_menu(s);
    if (kit::BeginMenu(kit::label(ICON_LC_EYE "  View mode"))) {
        draw_visibility_items(s);
        ImGui::EndMenu();
    }
    draw_collision_view_item(s);
    menu_command(s, Command::CycleVisibility);
    menu_command(s, Command::ShowStaleLighting);
    menu_command(s, Command::PreviewBakedOnly);
    menu_command(s, Command::PlacementOptions);
    if (kit::MenuItem(kit::label("Map cost"), nullptr, ui::map_cost_window_open(), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"}))
        ui::set_map_cost_window_open(!ui::map_cost_window_open());
    item_tooltip("menu.view.map_cost");
    f32 fov = ui::viewport_fov_deg();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.f);
    if (kit::SliderFloat(kit::label(ICON_LC_CAMERA "  Field of view"), &fov, ui::kViewFovMinDeg, ui::kViewFovMaxDeg, "%.0f deg")) ui::set_viewport_fov_deg(fov);
    if (ImGui::IsItemDeactivatedAfterEdit()) save_settings(s);
    kit::SetItemTooltip("The viewport camera's vertical field of view. Ctrl+[ and Ctrl+] change it by 5 degrees over the viewport.");
    if (kit::BeginMenu(kit::label(ICON_LC_LAYOUT_DASHBOARD "  Layout"))) {
        if (kit::MenuItem(kit::label("Simple"), nullptr, s.settings.layout == PanelLayout::Simple)) set_panel_layout(s, PanelLayout::Simple);
        item_tooltip("menu.view.layout_simple");
        if (kit::MenuItem(kit::label("Full"), nullptr, s.settings.layout == PanelLayout::Full)) set_panel_layout(s, PanelLayout::Full);
        item_tooltip("menu.view.layout_full");
        ImGui::Separator();
        kit::TextDisabled(kit::format("%s", ui_text("menu.view.frame_heading")));
        if (kit::MenuItem(kit::label("Classic"), nullptr, s.settings.ui_frame == UiFrame::Classic)) set_ui_frame_setting(s, UiFrame::Classic);
        item_tooltip("settings.layout_classic");
        if (kit::MenuItem(kit::label("New (preview)"), nullptr, s.settings.ui_frame == UiFrame::New)) set_ui_frame_setting(s, UiFrame::New);
        item_tooltip("settings.layout_new");
        ImGui::EndMenu();
    }
    menu_command(s, Command::ResetLayout);
}

void draw_help_menu(Shell& s) {
    if (kit::BeginMenu(kit::label(ICON_LC_MOUSE "  Camera and Mouse"))) {
        for (const char* key : {"help.fly", "help.orbit", "help.pan", "help.zoom", "help.select", "help.faces", "help.measure"}) {
            kit::TextUnformatted(kit::text(ui_text(key)));
            ImGui::SameLine(px(260));
            kit::TextDisabled(kit::format("%s", ui_shortcut(key)));
        }
        ImGui::EndMenu();
    }
    menu_command(s, Command::UserGuide);
    menu_command(s, Command::Shortcuts);
    menu_command(s, Command::Setup);
    menu_command(s, Command::CopyDiagnostics);
    menu_command(s, Command::About);
}

void draw_save_template_popup(Shell& s) {
    if (std::exchange(g_template_popup_requested, false)) ImGui::OpenPopup(kSaveTemplatePopup);
    if (!ImGui::BeginPopup(kSaveTemplatePopup)) return;
    kit::TextUnformatted("Template name");
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    kit::InputText(kit::label("##menu_template_name"), g_template_name.data(), g_template_name.size());
    kit::BeginDisabled(g_template_name[0] == '\0' || !s.session().is_open(), "why.template.needs");
    if (kit::Button("Save template")) {
        const Status saved = ui::save_as_template(s.controller, g_template_name.data());
        report(s, saved);
        if (saved.ok()) log(s, LogLevel::Success, std::string("Saved the template ") + g_template_name.data() + ". File > New map lists it.");
        ImGui::CloseCurrentPopup();
    }
    kit::EndDisabled();
    ImGui::EndPopup();
}

// File > Save version: the name is optional; save_version (versions.hpp) names an unnamed one by its time.
void draw_save_version_popup(Shell& s) {
    if (std::exchange(g_version_popup_requested, false)) ImGui::OpenPopup(kSaveVersionPopup);
    if (!ImGui::BeginPopup(kSaveVersionPopup)) return;
    kit::TextUnformatted("Version name (optional)");
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    kit::InputText(kit::label("##menu_version_label"), g_version_label.data(), g_version_label.size());
    kit::BeginDisabled(!s.session().is_open(), "why.level.none_open");
    if (kit::Button("Save version")) {
        // Success is said by the Versions code once the file is written (a big project writes in the background).
        report(s, save_version(s, g_version_label.data()));
        ImGui::CloseCurrentPopup();
    }
    kit::EndDisabled();
    ImGui::EndPopup();
}

}  // namespace

void request_save_v02_copy() {
    g_v02_checked = false;
    g_v02_asks_replace = false;
    g_v02_popup_requested = true;
}

namespace {

void list_v02_lines(const char* heading, const std::vector<std::string>& lines) {
    if (lines.empty()) return;
    kit::TextUnformatted(kit::text(heading));
    for (const std::string& line : lines) kit::BulletText(kit::format("%s", line.c_str()));
}

// File > Save a copy for EchoConstruct 0.2: a dry run lists what the copy loses (or why it cannot be made) before
// anything is written; the open project is never changed.
ImVec2 last_item_centre() {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    return {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f};
}

void draw_save_v02_copy_popup(Shell& s) {
    g_v02_probe = {};
    if (std::exchange(g_v02_popup_requested, false)) ImGui::OpenPopup(kSaveV02CopyPopup);
    if (!ImGui::BeginPopup(kSaveV02CopyPopup)) return;
    g_v02_probe.drawn = true;
    kit::TextUnformatted("Folder for the copy");
    if (kit::InputText(kit::label("##menu_v02_folder"), g_v02_folder.data(), g_v02_folder.size())) g_v02_checked = false;
    const std::filesystem::path folder = path_from_utf8(g_v02_folder.data());
    if (!g_v02_checked && g_v02_folder[0] != '\0') {
        g_v02_report = {};
        g_v02_check = ui::save_v02_copy(s.controller, folder, true, false, &g_v02_report);
        g_v02_checked = true;
        g_v02_asks_replace = false;
    }
    if (g_v02_checked) {
        for (const Diagnostic& d : g_v02_check.diagnostics()) kit::TextWrapped(kit::format("%s", d.message.c_str()));
        if (g_v02_check.ok()) {
            list_v02_lines("Left out of the copy:", g_v02_report.left_out);
            list_v02_lines("Kept as plain objects:", g_v02_report.plain);
            if (!g_v02_report.history_cut.empty()) kit::TextWrapped(kit::format("%s.", g_v02_report.history_cut.c_str()));
        }
    }
    const bool ready = g_v02_checked && g_v02_check.ok() && s.session().is_open();
    g_v02_probe.checked = g_v02_checked;
    g_v02_probe.ready = ready;
    g_v02_probe.asks_replace = g_v02_asks_replace;
    kit::BeginDisabled(!ready, "why.export.not_ready");
    if (g_v02_asks_replace) {
        kit::TextWrapped("A copy of this map is already in that folder. Replace it?");
        const bool replace = kit::Button("Replace");
        const ImVec2 at = last_item_centre();
        g_v02_probe.replace_x = at.x;
        g_v02_probe.replace_y = at.y;
        if (replace) {
            report(s, ui::save_v02_copy(s.controller, folder, false, true, nullptr));
            ImGui::CloseCurrentPopup();
        }
    } else {
        const bool save = kit::Button("Save copy");
        const ImVec2 at = last_item_centre();
        g_v02_probe.save_x = at.x;
        g_v02_probe.save_y = at.y;
        if (save) {
            const std::filesystem::path name = ui::v02_copy_name(s.session());
            std::error_code ec;
            if (std::filesystem::exists(folder / name, ec)) {
                g_v02_asks_replace = true;
            } else {
                report(s, ui::save_v02_copy(s.controller, folder, false, false, nullptr));
                ImGui::CloseCurrentPopup();
            }
        }
    }
    kit::EndDisabled();
    ImGui::SameLine();
    if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

}  // namespace

namespace {

void request_save_version() {
    if (menus6_mutant("versions-off")) return;
    g_version_label.fill('\0');
    g_version_popup_requested = true;
}

void request_save_template(Shell& s) {
    g_template_name.fill('\0');
    const std::string& map = s.session().map_name();
    map.copy(g_template_name.data(), std::min(map.size(), g_template_name.size() - 1));
    g_template_popup_requested = true;
}

struct ViewLayerItem {
    u32         bit;
    const char* label;
    const char* key;
};
constexpr ViewLayerItem kViewLayerItems[] = {
    {render::kViewMarkers, "Markers and grid", "view.layer.markers"},
    {render::kViewBounds, "Level bounds", "menu.view.volumes"},
    {render::kViewReflectionProbes, "Reflection probes", "view.layer.reflection_probes"},
    {render::kViewLightingVolumes, "Lighting volumes", "view.layer.lighting_volumes"},
    {render::kViewVolumetricLights, "Volumetric light volumes", "view.layer.volumetric_lights"},
};

}  // namespace

void show_view_layers(Shell& s, bool on) {
    for (const ViewLayerItem& layer : kViewLayerItems) set_view_layer(s, layer.bit, on);
    set_backdrop_shown(s, on);
}

void draw_visibility_items(Shell& s) {
    kit::TextDisabled("View mode");
    for (ViewMode mode : {ViewMode::InGame, ViewMode::Editor, ViewMode::Everything}) {
        if (kit::MenuItem(kit::label(view_mode_name(mode)), nullptr, s.settings.view_mode == mode)) set_view_mode(s, mode);
        item_tooltip(mode == ViewMode::InGame ? "view.mode.in_game" : mode == ViewMode::Editor ? "view.mode.editor" : "view.mode.everything");
    }
    ImGui::Separator();
    kit::TextDisabled("Show");
    kit::BeginDisabled(in_game_view(s), "why.view.in_game");
    for (const ViewLayerItem& layer : kViewLayerItems) {
        const bool on = (s.settings.view_layers & layer.bit) != 0;
        if (kit::MenuItem(kit::label(layer.label), nullptr, on)) {
            if (layer.bit == render::kViewBounds) run_command(s, Command::ShowVolumes);
            else set_view_layer(s, layer.bit, !on);
        }
        item_tooltip(layer.key);
    }
    if (kit::MenuItem(kit::label("Level backdrop"), nullptr, s.settings.show_backdrop)) set_backdrop_shown(s, !s.settings.show_backdrop);
    item_tooltip("view.layer.backdrop");
    if (kit::MenuItem(kit::label("Volumetric lights"), nullptr, s.settings.show_light_shafts)) set_light_shafts_shown(s, !s.settings.show_light_shafts);
    item_tooltip("view.layer.light_shafts");
    if (kit::MenuItem(kit::label("Dim inactive layers"), nullptr, s.settings.dim_layers)) set_layers_dimmed(s, !s.settings.dim_layers);
    item_tooltip("view.layer.dim_layers");
    for (const bool on : {true, false}) {
        if (kit::MenuItem(kit::label(on ? "Show all" : "Show none"))) show_view_layers(s, on);
    }
    draw_gizmo_menu(s);
    kit::EndDisabled();
    const bool everything = s.settings.view_mode == ViewMode::Everything;
    if (kit::MenuItem(kit::label("Hidden in game"), nullptr, everything)) set_view_mode(s, everything ? ViewMode::Editor : ViewMode::Everything);
    item_tooltip("view.layer.hidden_in_game");
}

BuildHooks& build_hooks() {
    static BuildHooks hooks;
    return hooks;
}

bool menus6_mutant(std::string_view arm) { return !arm.empty() && g_menus6_mutant == arm; }

void quest_badge_after_item(const char* text_key) {
    if (new_layout() && !ui::quest_dots_shown()) return;
    const ui::QuestFeatureBadge* badge = ui::quest_feature_badge(text_key);
    if (badge == nullptr) return;
    const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    const float  r = ImGui::GetFontSize() * 0.15f;
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(max.x - r * 2.f, min.y + r * 2.f), r, ImGui::GetColorU32(ImGuiCol_CheckMark));
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled) || !ImGui::BeginTooltip()) return;
    const std::string_view verdict = ui::quest_badge_verdict(*badge);
    ImGui::Separator();
    kit::TextUnformatted(kit::text(verdict.data(), verdict.data() + verdict.size()));
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
    kit::TextUnformatted(kit::text(badge->plain.data(), badge->plain.data() + badge->plain.size()));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

const char* command_off_reason(const Shell& s, Command id, const char* fallback) {
    if (menus6_mutant("toolbar-ungated")) return fallback;
    const char* gated = command_unavailable_reason(s, id);
    return gated != nullptr ? gated : fallback;
}

std::string command_state_reason(Shell& s, Command id) {
    if (menus6_mutant("reasonless") || command_enabled(s, id) || command_unavailable_reason(s, id) != nullptr) return {};
    switch (id) {
        case Command::BakeLighting:
        case Command::BakeLightingPreview: return bake_unavailable_reason(s);
        case Command::FitReflectionProbes:
            return probe_fit_running() ? std::string("The reflection probes are being fitted already.") : bake_unavailable_reason(s);
        case Command::ShowVolumes:
        case Command::ShowStaleLighting:
        case Command::CycleVisibility: return "The 3D view is not ready yet.";
        case Command::SolveLighting: return solve_lighting_blocked_reason(s);
        case Command::StopLightingSolve: return "No lighting solve is running.";
        default: break;
    }
    if (!s.session().is_open()) return "Open a level or start a new one first: File > New map or File > Open.";
    switch (id) {
        case Command::Undo: return "Nothing to undo yet.";
        case Command::Redo: return "Nothing to redo.";
        case Command::Export:
        case Command::Play: return "The editor is still starting up. Try again in a moment.";
        case Command::Paste: return "Copy or cut something first.";
        case Command::Cut:
        case Command::Delete:
            if (selection_locked(s)) return "The selection is locked. Unlock it first.";
            return "Select something first.";
        case Command::Copy:
        case Command::Duplicate:
        case Command::Deselect: return "Select something first.";
        default: return "Not available right now.";
    }
}

bool command_enabled(Shell& s, Command id) {
    if (!menus6_mutant("commands-open") && command_unavailable_reason(s, id) != nullptr) return false;
    const bool open = s.session().is_open();
    const bool selected = open && !s.controller.selection().empty();
    // Lights select beside the actors (D11): Duplicate, Delete and Deselect act on them too.
    const bool any_selected = selected || (open && !s.controller.selection().lights().empty());
    switch (id) {
        case Command::Save:
        case Command::SaveAs:
        case Command::SelectAll:
        case Command::FrameSelection: return open;
        case Command::Export:         return open && build_hooks().start_export != nullptr;
        case Command::Play:           return open && build_hooks().start_play != nullptr;
        case Command::Undo:           return open && (!s.controller.undo_label().empty() || prop_is_last_edit(s));
        case Command::Redo:           return open && !s.controller.redo_label().empty();
        case Command::Copy:           return any_selected;
        case Command::Duplicate:      return any_selected || selected_volumetric_light(s).has_value();
        case Command::Cut:            return any_selected && !selection_locked(s);
        case Command::Delete:
            return (any_selected && !selection_locked(s)) || selected_collision(s).has_value() || !s.controller.selection().backdrop().empty()
                   || selected_volumetric_light(s).has_value();
        case Command::Paste:          return s.controller.can_paste();
        case Command::Deselect:
            return any_selected || s.controller.previewing()
                   || (open && s.controller.scene_object().has_value() && volsel_mutant() != VolselMutant::NoEscape);
        case Command::ShowVolumes:    return s.renderer != nullptr;
        case Command::BakeLighting:
        case Command::BakeLightingPreview: return bake_available(s);
        case Command::FitReflectionProbes: return bake_available(s) && !probe_fit_running();
        case Command::ShowStaleLighting: return s.renderer != nullptr;
        case Command::CycleVisibility:   return s.renderer != nullptr;
        case Command::AddSpawnBlue:
        case Command::AddSpawnOrange:
        case Command::AddSpawnSpectator:
        case Command::AddTriggerVolume:
        case Command::AddTeleport:
        case Command::AddSpawnSocial:
        case Command::OpenAdd:        return open;
        case Command::ViewTop:
        case Command::ViewFront:
        case Command::ViewSide:
        case Command::ViewPerspective: return open && s.renderer != nullptr;
        case Command::HideSelection:
        case Command::IsolateSelection:
        case Command::LockSelection:  return hide_unavailable_reason(s) == nullptr;
        case Command::ShowAll:        return open && hidden_count(s) != 0;
        case Command::SelectSimilar:  return select_similar_unavailable_reason(s) == nullptr;
        case Command::FindReplace:    return find_replace_unavailable_reason(s) == nullptr;
        case Command::PlacementOptions: return placement_options_unavailable_reason(s) == nullptr;
        case Command::FaceMode:
        case Command::SaveAsTemplate:
        case Command::SaveVersion:
        case Command::Versions:       return open;
        case Command::PreviewBakedOnly: return open && s.renderer != nullptr;
        case Command::SolveLighting:  return solve_lighting_blocked_reason(s).empty();
        case Command::StopLightingSolve: return lighting_solve_running();
        default:                      return true;
    }
}

void draw_command_item(Shell& s, Command id) { menu_command(s, id); }

void run_command(Shell& s, Command id, const UserIntent& intent) {
    if (id != Command::SolveLighting) return run_command(s, id);
    if (command_unavailable_reason(s, id) != nullptr) return;
    if (std::string why = run_solve_lighting_command(s, intent); !why.empty()) log(s, LogLevel::Warning, why);
}

static void delete_what_is_selected(Shell& s) {
    if (selected_collision(s)) delete_selected_collision(s);
    else if (selected_probe(s)) delete_selected_probe(s);
    else if (selected_volumetric_light(s)) delete_selected_volumetric_light(s);
    else if (!s.controller.selection().backdrop().empty()) delete_selected_backdrop(s);
    else delete_selection(s);
}

static void ask_delete(Shell& s) {
    const ui::Selection& picked = s.controller.selection();
    const std::size_t    count = picked.actors().size() + picked.lights().size();
    ask(s, {.title = count > 1 ? "Delete " + std::to_string(count) + " objects?" : "Delete this?", .text = "Undo brings it back.", .yes = "Delete", .danger = true,
            .on_yes = [](Shell& shell, const std::string&) { delete_what_is_selected(shell); }});
}

void run_command(Shell& s, Command id) {
    if (id == Command::SolveLighting) {
        log(s, LogLevel::Warning, "Solve lighting (slow) runs only from a menu, a button, a shortcut or an agent request");
        return;
    }
    if (!menus6_mutant("commands-open") && command_unavailable_reason(s, id) != nullptr) return;
    if (new_layout() && run_in_new_layout(s, id)) return;
    switch (id) {
        case Command::NewFromTemplate: open_new_map_window(); break;
        case Command::OpenProject:     open_project_dialog(s); break;
        case Command::Save:            save(s); break;
        case Command::SaveAs:          save_as(s); break;
        case Command::Export:
            if (build_hooks().start_export) build_hooks().start_export(s);
            break;
        case Command::Play:
            if (build_hooks().start_play) build_hooks().start_play(s);
            break;
        case Command::Exit:            request_exit(s); break;
        case Command::Undo:
            if (drag_copies_open()) cancel_drag(s);   // the copies being dragged are the newest edit
            else undo(s);
            break;
        case Command::Redo:            redo(s); break;
        case Command::Cut:
            cancel_drag(s);
            pick_door_frames(s);
            report(s, s.controller.cut_selection());
            break;
        case Command::Copy: {
            pick_door_frames(s);
            report(s, s.controller.copy_selection());
            const std::size_t objects = s.controller.clipboard().entries.size(), lights = s.controller.clipboard().lights.size();
            std::string       copied = objects != 0 || lights == 0 ? std::to_string(objects) + (objects == 1 ? " object" : " objects") : "";
            if (lights != 0) copied += (copied.empty() ? "" : " and ") + std::to_string(lights) + (lights == 1 ? " light" : " lights");
            log(s, LogLevel::Info, "Copied " + copied + ".");
            break;
        }
        case Command::Paste:
            cancel_drag(s);
            paste(s);
            break;
        case Command::Duplicate:
            if (selected_volumetric_light(s)) duplicate_selected_volumetric_light(s);
            else duplicate_selection(s);
            break;
        case Command::Delete:
            if (new_layout() && s.settings.ask_before_delete) ask_delete(s);
            else delete_what_is_selected(s);
            break;
        case Command::SelectAll:       select_all(s); break;
        case Command::Deselect:
            if (s.controller.previewing()) cancel_drag(s);
            else s.controller.clear_selection();
            break;
        case Command::FrameSelection:  frame_selection(s); break;
        case Command::ShowVolumes:
            set_view_layer(s, render::kViewBounds, (s.settings.view_layers & render::kViewBounds) == 0);
            break;
        case Command::ResetLayout:     s.reset_layout = true; break;
        case Command::MoveTool:        s.tool = Tool::Move; break;
        case Command::RotateTool:      s.tool = Tool::Rotate; break;
        case Command::ScaleTool:       s.tool = Tool::Scale; break;
        case Command::Shortcuts:       open_shortcuts_sheet(); break;
        case Command::Setup:           open_first_run(); break;
        case Command::About:           open_about_window(); break;
        case Command::UserGuide:       show_panel("Guide"); break;
        case Command::AddSpawnBlue:      add_spawn(s, model::gameplay::Team::Blue); break;
        case Command::AddSpawnOrange:    add_spawn(s, model::gameplay::Team::Orange); break;
        case Command::AddSpawnSpectator: add_spawn(s, model::gameplay::Team::Spectator); break;
        case Command::AddSpawnSocial:    add_spawn(s, model::gameplay::Team::Social); break;
        case Command::AddTriggerVolume:  add_trigger_volume(s); break;
        case Command::AddTeleport:       add_teleport(s); break;
        case Command::BakeLighting:        request_bake(s, bakes::BakeQuality::Final); break;
        case Command::BakeLightingPreview: request_bake(s, bakes::BakeQuality::Preview); break;
        case Command::FitReflectionProbes: fit_reflection_probes(s); break;
        case Command::ShowStaleLighting: toggle_stale_hatch(); break;
        case Command::CycleVisibility: cycle_view_mode(s); break;
        case Command::OpenCommandSearch: open_command_search(s); break;
        case Command::OpenAdd:         open_add_popup(s, {}); break;
        case Command::ModeBuild:       set_ui_mode(s, UiMode::Build); break;
        case Command::ModeLight:       set_ui_mode(s, UiMode::Light); break;
        case Command::ModeScript:      set_ui_mode(s, UiMode::Script); break;
        case Command::ModeScreens:     set_ui_mode(s, UiMode::Screens); break;
        case Command::ModeGamemode:    set_ui_mode(s, UiMode::Gamemode); break;
        case Command::ModePublish:     set_ui_mode(s, UiMode::Publish); break;
        case Command::OpenPreferences: open_preferences(s, PrefSection::Game); break;
        case Command::ViewTop:          set_view_axis(s, ViewAxis::Top); break;
        case Command::ViewFront:        set_view_axis(s, ViewAxis::Front); break;
        case Command::ViewSide:         set_view_axis(s, ViewAxis::Side); break;
        case Command::ViewPerspective:  set_view_axis(s, ViewAxis::Perspective); break;
        case Command::HideSelection:    hide_selection(s); break;
        case Command::IsolateSelection: isolate_selection(s); break;
        case Command::ShowAll:          show_all(s); break;
        case Command::LockSelection:    toggle_lock_selection(s); break;
        case Command::SelectSimilar:    select_similar(s); break;
        case Command::FindReplace:      open_find_replace(s); break;
        case Command::PlacementOptions: open_placement_options(s); break;
        case Command::FaceMode:         toggle_face_mode(s); break;
        case Command::PreviewBakedOnly: set_baked_only_preview_shown(s, !baked_only_preview_shown()); break;
        case Command::SaveAsTemplate:   request_save_template(s); break;
        case Command::CopyDiagnostics:  copy_diagnostics(s); break;
        case Command::SaveVersion:      request_save_version(); break;
        case Command::Versions:         if (!menus6_mutant("versions-off")) open_versions(s); break;
        case Command::SolveLighting:    break;   // refused above: it runs only with an intent
        case Command::StopLightingSolve: cancel_lighting_fit(); break;
        case Command::SelectTool:       s.tool = Tool::Select; break;
        case Command::Count:           break;
    }
}

namespace tip {
constexpr std::string_view objective = "menu.gameplay.objective";
constexpr std::string_view button = "menu.gameplay.button";
constexpr std::string_view screen = "menu.gameplay.screen";
constexpr std::string_view kiosk = "menu.gameplay.kiosk";
constexpr std::string_view audio = "menu.gameplay.audio";
constexpr std::string_view ambient_sound = "menu.gameplay.ambient_sound";
constexpr std::string_view sound_point = "menu.gameplay.sound_point";
constexpr std::string_view gamemode = "menu.gameplay.gamemode";
constexpr std::array all{objective, button, screen, kiosk, audio, ambient_sound, sound_point, gamemode};
}  // namespace tip

// U2: the game's own kiosks (canvas, buttons and script).
static void draw_stock_kiosk_menu(Shell& s) {
    const bool kiosks_open = kit::BeginMenu(kit::label(ICON_LC_MONITOR "  Insert Stock Kiosk"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    item_tooltip(tip::kiosk);
    if (!kiosks_open) return;
    if (const persist::LibraryKiosk* picked = draw_kiosk_items(s)) {
        Trs at;
        at.pos = viewport_centre_surface(s);
        report(s, s.controller.add_library_kiosk(*picked, at));
    }
    ImGui::EndMenu();
}

// U1b: a real stock button (CR15ButtonInteractCR with its companions and script), copied from the commonest
// stock shape.
namespace {

// The first Add Button surveys several stock levels on a worker; the pick is kept per corpus, so later
// clicks place at once.
struct ButtonSurveyOutcome {
    Result<persist::StockButtonPick> pick;
    Status                           skipped;
};
struct ButtonSurvey {
    std::future<ButtonSurveyOutcome>        running;
    std::filesystem::path                   corpus;   // what `running` or `pick` surveyed
    std::string                             level;    // the open level when the click asked for a button
    Trs                                     at;
    std::optional<persist::StockButtonPick> pick;
    std::filesystem::path                   empty_corpus;   // a finished survey found nothing to copy here
};
ButtonSurvey g_button_survey;
constexpr const char* kNoButtonReason = "Add Button found no stock button to copy in these game files. Check that Settings > Game files "
                                        "points at a complete game install, then restart the editor to look again.";
constexpr const char* kNoScreenReason = "New screen found no stock screen to copy in these game files. Check that Settings > Game files "
                                        "points at a complete game install, then restart the editor to look again.";

void place_stock_button(Shell& s, const persist::StockButtonPick& pick, const Trs& at) {
    const Status placed = s.controller.add_stock_button(pick, at);
    report(s, placed);
    message(s, placed.ok() ? "The button is in the map." : placed.diagnostics().front().message);
}

void poll_button_survey(Shell& s) {
    ButtonSurvey& b = g_button_survey;
    if (!b.running.valid() || b.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ButtonSurveyOutcome outcome = b.running.get();
    report(s, outcome.skipped);
    if (!outcome.pick.has_value()) {
        Status refused;
        for (const Diagnostic& d : outcome.pick.diagnostics()) refused.add(d);
        if (refused.ok()) refused.add(Diagnostic{Severity::Blocking, "BUTTON.NO_PICK", kNoButtonReason, {}, {}});
        report(s, refused);
        message(s, refused.diagnostics().front().message);
        b.empty_corpus = b.corpus;
        return;
    }
    b.pick = outcome.pick.value();
    if (!s.session().is_open() || s.session().map_name() != b.level || s.session().corpus() != b.corpus) {
        log(s, LogLevel::Warning, "Add Button: the level changed while the stock button was being found; choose Add Button again.");
        return;
    }
    place_stock_button(s, *b.pick, b.at);
}

}  // namespace

// W4-F15a: Gameplay > Audio. An ambient sound playing one event of the game's banks (searchable, stock ambient
// sounds first), or a sound point that scripts post events on.
static void draw_audio_menu(Shell& s) {
    const bool audio_open = kit::BeginMenu(kit::label("Audio"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    item_tooltip(tip::audio);
    if (!audio_open) return;
    const std::shared_ptr<const ui::SoundEventCatalog> catalog = ui::sound_events();
    const bool listed = kit::BeginMenu(kit::label("Add Ambient Sound"), kit::enabled_unless(ui::shown_text(catalog->empty() ? ui::sound_events_unavailable() : std::string())));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (catalog->empty()) {
            kit::SetTooltip(kit::format("%s", ui::sound_events_unavailable().c_str()));
        } else {
            kit::SetTooltip(kit::format("%s", ui_text(tip::ambient_sound)));
        }
    }
    if (listed) {
        static char filter[64] = "";
        static std::string searched = "\x01";
        static std::vector<const ui::SoundEvent*> hits;
        static std::shared_ptr<const ui::SoundEventCatalog> searched_in;   // keeps `hits` valid when a new list arrives
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22.f);
        kit::InputTextWithHint(kit::label("##sound_filter"), "Search by bank, name or id", filter, sizeof filter);
        if (searched != filter || searched_in != catalog) {
            searched = filter;
            searched_in = catalog;
            catalog->search(searched, hits);
        }
        kit::TextDisabled(kit::format("%zu sounds", hits.size()));
        if (ImGui::BeginChild("##sound_list", ImVec2(ImGui::GetFontSize() * 24.f, ImGui::GetFontSize() * 18.f))) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(hits.size()));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    ImGui::PushID(i);
                    if (kit::Selectable(kit::label(hits[i]->label.c_str()))) {
                        Trs at;
                        at.pos = viewport_centre_surface(s);
                        report(s, s.controller.add_ambient_sound(hits[i]->id, at));
                    }
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndChild();
        ImGui::EndMenu();
    }
    if (kit::MenuItem(kit::label("Add Sound Point (for scripts)"))) {
        Trs at;
        at.pos = viewport_centre_surface(s);
        report(s, s.controller.add_sound_point(at));
    }
    item_tooltip(tip::sound_point);
    if (kit::MenuItem(kit::label("Add Reverb Zone"))) report(s, place_reverb_zone(s, viewport_centre_surface(s)));
    kit::SetItemTooltip([&] { return kit::format("%s", "An 8 x 5 x 8 m box where players hear a reverb from the game's sound banks. "
                                "Click it to change it in Details."); });
    ImGui::Separator();
    const char* import_off = custom_sound_import_off_reason(s);
    if (kit::MenuItem(kit::label("Import Sound..."), nullptr, false, kit::enabled_unless(kit::text(import_off != nullptr ? import_off : ""))))
        pick_custom_sound_wav(s);
    if (import_off == nullptr) {
        kit::SetItemTooltip([&] { return kit::format("%s", "Add a sound of your own from a WAV file. It plays in game from the map's own "
                                                           "sound bank and shows in every sound picker beside the game's sounds."); });
    }
    if (kit::MenuItem(kit::label("Project Sounds..."))) open_custom_sounds_window();
    kit::SetItemTooltip([&] { return kit::format("%s", "The sounds this project imported: volume, 3D, max distance, loop, and delete."); });
    ImGui::EndMenu();
}

static void draw_add_button_item(Shell& s) {
    ButtonSurvey& b = g_button_survey;
    const bool surveying = b.running.valid();
    const char* empty = stock_survey_off_reason(s, false);
    const bool clicked = kit::MenuItem(kit::label(surveying ? ICON_LC_MONITOR "  Add Button (finding a stock button...)" : ICON_LC_MONITOR "  Add Button"),
                                         nullptr, false, kit::EnabledIf{s.session().is_open() && !surveying && empty == nullptr, "why.menu.stock_survey"});
    if (empty == nullptr) item_tooltip(tip::button);
    else kit::SetItemTooltip([&] { return kit::format("%s", empty); });
    if (clicked) request_add_button(s, viewport_centre_surface(s));
}

void request_add_button(Shell& s, Vec3 point) {
    ButtonSurvey& b = g_button_survey;
    if (const char* empty = stock_survey_off_reason(s, false)) {
        log(s, LogLevel::Warning, empty);
        message(s, empty);
        return;
    }
    // Replacing a running search would hold the window until that search ends.
    message(s, "The editor is looking for a button in the game's levels. It appears where you put it when it is found.");
    if (b.running.valid()) {
        b.at.pos = point;
        return;
    }
    Result<std::vector<persist::StockKiosk>> templates = s.controller.stock_button_templates(s.settings.roster);
    if (!templates.has_value()) {
        Status refused;
        for (const Diagnostic& d : templates.diagnostics()) refused.add(d);
        report(s, refused);
        message(s, templates.diagnostics().front().message);
        return;
    }
    Trs at;
    at.pos = point;
    if (b.pick && b.corpus == s.session().corpus()) {
        place_stock_button(s, *b.pick, at);
        return;
    }
    b.pick.reset();
    b.corpus = s.session().corpus();
    b.level = s.session().map_name();
    b.at = at;
    b.running = ui::app_async([corpus = b.corpus, list = std::move(templates.value())] {
        Status skipped;
        Result<persist::StockButtonPick> pick = ui::EditorController::survey_stock_buttons(corpus, list, skipped);
        return ButtonSurveyOutcome{std::move(pick), std::move(skipped)};
    });
    log(s, LogLevel::Info, "Add Button: finding a stock button to copy (the first time loads up to "
                               + std::to_string(persist::kButtonSurveyLevels) + " stock levels)...");
}

// R-SCREEN: New screen copies a real stock screen (a canvas actor without buttons or scripts), found the way Add
// Button finds its button: the first request surveys the stock kiosks' levels on a worker.
namespace {
ButtonSurvey g_screen_survey;
}  // namespace

const char* stock_survey_off_reason(Shell& s, bool screen) {
    const ButtonSurvey& b = screen ? g_screen_survey : g_button_survey;
    if (menus6_mutant("no-pick-retries") || b.empty_corpus.empty() || b.empty_corpus != s.session().corpus()) return nullptr;
    return screen ? kNoScreenReason : kNoButtonReason;
}

static void draw_new_screen_item(Shell& s) {
    const char* empty = stock_survey_off_reason(s, true);
    const bool clicked = kit::MenuItem(kit::label(ICON_LC_MONITOR "  New Screen"), nullptr, false,
                                         kit::EnabledIf{s.session().is_open() && empty == nullptr, "why.level.none_open"});
    if (empty == nullptr) item_tooltip(tip::screen);
    else kit::SetItemTooltip([&] { return kit::format("%s", empty); });
    if (!clicked) return;
    screens_page_new_screen(s);
}

void shutdown_add_button() {
    if (g_button_survey.running.valid()) g_button_survey.running.wait();
}

void draw_screen_add_items(Shell& s) {
    draw_add_button_item(s);
    draw_new_screen_item(s);
    draw_stock_kiosk_menu(s);
}

void draw_menu_windows(Shell& s) {
    poll_button_survey(s);
    poll_quest_library(s);
    poll_script_places(s);
    poll_ready_mode(s);
    draw_template_picker(s);
    draw_agent_windows(s);
    draw_preflight_gate(s);
    if (new_layout()) watch_selection(s);
    else draw_arrange_popups(s);
    draw_find_replace(s);
    draw_shortcuts_sheet(s);
    draw_save_template_popup(s);
    draw_save_version_popup(s);
    draw_save_v02_copy_popup(s);
    draw_versions(s);
    draw_custom_sounds_window(s);
}

// The menu that exists only while a packet has registered a command into it.
constexpr std::string_view kGraphMenu = "Graph";

static bool begin_ext_menu(std::string_view name) {
    const std::string text(name);
    return kit::BeginMenu(kit::label(text.c_str()));
}

static void ext_menu_item(Shell& s, const ExtCommand& command) {
    const std::string text(command.label), shortcut(command.shortcut);
    const std::string why = command.unavailable != nullptr ? command.unavailable(s) : std::string();
    const bool        checked = command.checked != nullptr && command.checked(s);
    if (kit::MenuItem(kit::label(text.c_str()), kit::opt_text(shortcut.empty() ? nullptr : shortcut.c_str()), checked, kit::enabled_unless(ui::shown_text(why)))) command.run(s);
}

// ext_commands() is ordered by menu: a menu's own items come first, then one run per submenu.
static void draw_ext_items(Shell& s, std::string_view menu, bool after_other_items) {
    const std::span<const ExtCommand> commands = ext_commands();
    for (std::size_t i = 0; i < commands.size();) {
        const std::string_view at = commands[i].menu;
        std::size_t            end = i + 1;
        while (end < commands.size() && commands[end].menu == at) ++end;
        const bool nested = at.size() > menu.size() && at.starts_with(menu) && at[menu.size()] == '/';
        if (at == menu || nested) {
            if (std::exchange(after_other_items, false)) ImGui::Separator();
            if (!nested || begin_ext_menu(at.substr(menu.size() + 1))) {
                for (std::size_t k = i; k < end; ++k) ext_menu_item(s, commands[k]);
                if (nested) ImGui::EndMenu();
            }
        }
        i = end;
    }
}

void draw_ext_menu_items(Shell& s, std::string_view menu) { draw_ext_items(s, menu, true); }

// A refused registration is a mistake in the build, not something the user did: said once, as an error in the
// log (which also raises a toast), so it cannot go unseen while the command is missing from its menu.
static void report_refused_ext_commands(Shell& s) {
    static bool reported = false;
    if (std::exchange(reported, true)) return;
    for (const std::string& problem : ext_command_problems()) log(s, LogLevel::Error, "A menu command was left out of this build: " + problem);
}

void draw_main_menus(Shell& s) {
    report_refused_ext_commands(s);
    const bool file_open = kit::BeginMenu(kit::label("File"));
    probe_click_targets().file_menu = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    if (file_open) {
        draw_file_menu(s);
        draw_ext_menu_items(s, "File");
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label("Edit"))) {
        draw_edit_menu(s);
        draw_ext_menu_items(s, "Edit");
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label("Arrange"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) {
        draw_arrange_menu_items(s);
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label("Gameplay"))) {
        menu_command(s, Command::AddTriggerVolume);
        menu_command(s, Command::AddTeleport);
        draw_add_spawn_menu(s);
        draw_add_objective_menu(s, std::nullopt);
        draw_screen_add_items(s);
        draw_audio_menu(s);
        ImGui::Separator();
        draw_template_menu_items(s, std::nullopt);
        ImGui::Separator();
        for (const PanelSpec* panel : registered_panels())
            if (std::string_view(panel->id) == "Gamemode" && kit::PanelMenuItem(*panel, kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) show_panel(panel->id);
        item_tooltip(tip::gamemode);
        draw_ext_menu_items(s, "Gameplay");
        ImGui::EndMenu();
    }
    draw_add_menu(s, {});
    if (ext_menu_item_count(kGraphMenu) != 0 && begin_ext_menu(kGraphMenu)) {
        draw_ext_items(s, kGraphMenu, false);
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label(kViewMenuName))) {
        draw_view_menu(s);
        draw_ext_menu_items(s, kViewMenuName);
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label("Help"))) {
        draw_help_menu(s);
        ImGui::EndMenu();
    }
}

void draw_menu_bar(Shell& s) {
    draw_menu_windows(s);
    if (!ImGui::BeginMainMenuBar()) return;
    draw_main_menus(s);
    draw_level_name_field(s);
    ImGui::EndMainMenuBar();
}

void draw_edit_context_items(Shell& s) {
    for (Command id : {Command::Cut, Command::Copy, Command::Paste, Command::Duplicate, Command::Delete}) {
        menu_command(s, id);
    }
}

void draw_add_spawn_menu(Shell& s) {
    if (!kit::BeginMenu(kit::label(ICON_LC_MAP_PIN "  Add Spawn Point"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) return;
    for (Command id : {Command::AddSpawnBlue, Command::AddSpawnOrange, Command::AddSpawnSpectator, Command::AddSpawnSocial}) {
        menu_command(s, id);
    }
    ImGui::EndMenu();
}

void draw_add_objective_menu(Shell& s, std::optional<Vec3> surface) {
    const bool objective_open = kit::BeginMenu(kit::label(ICON_LC_FLAG "  Add Combat Objective"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"});
    item_tooltip(tip::objective);
    if (!objective_open) return;
    const Vec3 at = surface ? *surface : viewport_centre_surface(s);
    if (kit::MenuItem(kit::label("Capture point here"))) (void)place_kit_by_key(s, "combat_capture_point", at);
    if (ImGui::IsItemHovered()) kit::SetTooltip("The stock capture point with its zone, from Dyson. Teams score by holding the zone.");
    if (kit::MenuItem(kit::label("Payload cart and track here"))) (void)place_kit_by_key(s, "combat_payload", at);
    if (ImGui::IsItemHovered()) kit::SetTooltip("The stock payload cart and its track, from Fission. Edit the track from the cart's card.");
    // A point goes after the selected track point, or at the end of the selected cart's track.
    std::optional<ActorId> after;
    if (const std::span<const ActorId> picked = s.controller.selection().actors(); picked.size() == 1) {
        if (const model::Actor* a = model::find_actor(s.controller.document(), picked.front())) {
            if (ui::is_track_point(*a)) after = a->id;
            else if (ui::is_track_mover(*a))
                if (Result<ui::PayloadTrack> track = ui::payload_track(s.controller.document(), a->id); track.has_value())
                    after = track.value().points.back().id;
        }
    }
    if (kit::MenuItem(kit::label("Track point here"), nullptr, false, kit::EnabledIf{after.has_value(), "why.menu.no_track"})) {
        Result<persist::AuthoredCommand> cmd = ui::author_insert_track_point(s.controller.document(), *after, at, s.session().map_name());
        const Status done = cmd.has_value() ? s.controller.submit_command(std::move(cmd.value()), "Add track point")
                                            : Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
        for (const Diagnostic& d : done.diagnostics()) log(s, log_level(d), d.message);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip(kit::format(after ? "Adds a copy of a stock track point here, right after the selected one."
                                : "Select a track point or the payload cart first."));
    ImGui::EndMenu();
}

void draw_add_light_menu(Shell& s, std::optional<Vec3> surface) {
    if (!kit::BeginMenu(kit::label(ICON_LC_LIGHTBULB "  Add Light"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) {
        // Once open, the item rect is the submenu window's; the closed item's centre stays the one to hover.
        light_click_targets().menu_add_light = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f,
                                                      (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
        return;
    }
    const auto item = [&](const char* label, LightKind kind, std::optional<ImVec2>* target, const char* tip) {
        const bool chosen = kit::MenuItem(kit::gated_label(label));
        item_tooltip(tip);
        if (target) {
            *target = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f,
                             (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
        }
        if (chosen) add_light_on_surface(s, kind, surface ? *surface : viewport_centre_surface(s));
    };
    item(ICON_LC_LIGHTBULB "  Point light", LightKind::Point, &light_click_targets().menu_add_point, "menu.add_light.point");
    item(ICON_LC_FLASHLIGHT "  Spot light", LightKind::Spot, nullptr, "menu.add_light.spot");
    // The level keeps one sun; a second directional light is a plain one.
    const bool has_sun = level_has_sun(s);
    item(has_sun ? ICON_LC_SUN_MEDIUM "  Directional light" : ICON_LC_SUN "  Sun", LightKind::Directional, nullptr,
         has_sun ? "menu.add_light.directional" : "menu.add_light.sun");
    ImGui::EndMenu();
}

void add_reflection_probe_at_click(Shell& s) {
    const Status added = ui::add_reflection_probe_here(s.controller, ui::snapshot_for_export(s.session()), g_context_hit);
    for (const Diagnostic& d : added.diagnostics()) log(s, added.ok() ? LogLevel::Warning : LogLevel::Error, d.message);
    if (!added.ok()) return;
    log(s, LogLevel::Success, "Added a reflection probe half a metre off the surface. Bake to capture it; Undo removes it.");
    refresh_probe_coverage(s);
}

void open_viewport_context_menu(std::optional<Vec3> surface, std::optional<ui::SurfaceHit> hit) {
    g_context_surface = surface;
    g_context_hit = hit;
    ImGui::OpenPopup(kViewportMenu);
}

// The new layout's right click with nothing picked.
static void empty_place_entries(std::vector<MenuEntry>& out) {
    constexpr auto needs_map = [](const Shell& shell) -> const char* { return shell.controller.session().is_open() ? nullptr : "Open or make a map first"; };
    if (ui::selected_vis_zone()) {
        out.push_back({.icon = ICON_LC_SCAN_EYE, .label = "See what players in this zone see", .run = see_from_zone, .checked = seen_from_zone});
        out.push_back({});
    }
    out.push_back({.icon = ICON_LC_CLIPBOARD_PASTE, .label = "Paste", .run = [](Shell& shell) { run_command(shell, Command::Paste); }, .unavailable = needs_map,
                   .shortcut = command_shortcut_text(Command::Paste)});
    out.push_back({.icon = ICON_LC_BOX_SELECT, .label = "Select everything", .run = [](Shell& shell) { run_command(shell, Command::SelectAll); },
                   .unavailable = needs_map, .shortcut = command_shortcut_text(Command::SelectAll)});
}

void draw_viewport_context_menu(Shell& s) {
    ECHO_TEST_OPEN(kViewportMenu);
    if (!ImGui::BeginPopup(kViewportMenu)) return;
    if (new_layout()) {
        static std::vector<MenuEntry> entries;
        if (ImGui::IsWindowAppearing()) {
            entries.clear();
            const ui::Selection& picked = s.controller.selection();
            if (picked.actors().empty() && picked.lights().empty()) empty_place_entries(entries);
            else object_menu_entries(s, entries);
        }
        draw_menu_entries(s, entries);
        if (s.session().is_open()) {
            ImGui::Separator();
            draw_add_menu(s, AddPlace{g_context_surface});
        }
        ImGui::EndPopup();
        return;
    }
    if (!s.controller.selection().empty()) {
        menu_command(s, Command::FrameSelection);
        ImGui::Separator();
        if (!s.controller.selection().actors().empty()) {
            draw_make_into_menu(s, s.controller.selection().actors());
            ImGui::Separator();
        }
        draw_edit_context_items(s);
        if (!s.controller.selection().actors().empty()) {
            draw_arrange_submenu(s);
            ImGui::Separator();
            menu_command(s, Command::SelectSimilar);
            for (Command id : {Command::HideSelection, Command::IsolateSelection, Command::LockSelection}) menu_command(s, id);
            ImGui::Separator();
            draw_export_mesh_menu(s);
        }
    } else if (!s.controller.selection().lights().empty()) {
        draw_edit_context_items(s);
    } else {
        menu_command(s, Command::Paste);
    }
    ImGui::Separator();
    draw_add_menu(s, AddPlace{g_context_surface});
    draw_add_light_menu(s, g_context_surface);
    draw_add_spawn_menu(s);
    draw_add_objective_menu(s, g_context_surface);
    draw_template_menu_items(s, g_context_surface);
    menu_command(s, Command::PlacementOptions);
    const std::string probe_blocked = bake_unavailable_reason(s);
    if (kit::MenuItem(kit::label(ICON_LC_APERTURE "  Add reflection probe here"), nullptr, false, kit::enabled_unless(ui::shown_text(probe_blocked)))) add_reflection_probe_at_click(s);
    if (probe_blocked.empty()) item_tooltip("menu.viewport.add_probe");
    else if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", probe_blocked.c_str()));
    ImGui::Separator();
    if (hidden_count(s) != 0) menu_command(s, Command::ShowAll);
    menu_command(s, Command::SelectAll);
    menu_command(s, Command::Deselect);
    ImGui::EndPopup();
}

void draw_hierarchy_space_menu(Shell& s) {
    if (!ImGui::BeginPopupContextItem("##hierarchy_space")) return;
    menu_command(s, Command::Paste);
    draw_add_menu(s, {});
    draw_add_light_menu(s, std::nullopt);
    draw_add_spawn_menu(s);
    draw_add_objective_menu(s, std::nullopt);
    ImGui::Separator();
    menu_command(s, Command::SelectAll);
    menu_command(s, Command::Deselect);
    ImGui::EndPopup();
}

}  // namespace echo::shell
