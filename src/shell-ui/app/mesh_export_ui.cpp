#include <windows.h>
#include <ui/object_names.hpp>
#include <commdlg.h>
#include <shellapi.h>

#include <cstdio>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <imgui_internal.h>

#include <echo/foundation/primitives.hpp>

#include "commands.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

using MeshExportOptions = ui::EditorController::MeshExportOptions;

bool g_keep_position = false;
bool g_every_lod = false;

ImVec2 item_centre() {
    return ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
}

fs::path default_export_folder(Shell& s) {
    const fs::path project = s.session().project_path().empty() ? untitled_project_path(s) : s.session().project_path();
    return project.parent_path() / "exports";
}

std::string file_name_from(std::string name) {
    for (char& c : name)
        if (std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos || static_cast<unsigned char>(c) < 0x20) c = '_';
    if (name.size() > 120) name.resize(120);
    return name + ".glb";
}

std::string actor_label(Shell& s, ActorId id) {
    if (const model::Actor* a = model::find_actor(s.controller.document(), id))
        return ui::shown_object_name(*a);
    return "props";
}

std::string suggested_name(Shell& s, std::span<const ActorId> actors) {
    return file_name_from(actors.size() == 1 ? actor_label(s, actors.front()) : "props");
}

fs::path choose_mesh_file(Shell& s, const std::string& suggested) {
    if (const auto& scripted = project_prompts().choose_mesh_file) return scripted(suggested);
    const fs::path folder = default_export_folder(s);
    std::error_code ec;
    fs::create_directories(folder, ec);
    std::wstring buffer = echo::utf16_from_utf8(suggested);
    buffer.resize(MAX_PATH);
    const std::wstring initial_dir = folder.wstring();
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"glTF binary (*.glb)\0*.glb\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"glb";
    ofn.lpstrInitialDir = initial_dir.c_str();
    ofn.lpstrTitle = L"Export mesh";
    ofn.Flags = OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameW(&ofn)) return {};
    return fs::path(buffer.c_str());
}

std::vector<ActorId> export_targets(Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    return {picked.begin(), picked.end()};
}

// For a whole-object export: a selected object under another selected object is already in that one's file.
std::vector<ActorId> top_level_targets(Shell& s) {
    const std::vector<ActorId> picked = export_targets(s);
    const std::unordered_set<u32> selected = [&] {
        std::unordered_set<u32> ids;
        for (const ActorId id : picked) ids.insert(static_cast<u32>(id));
        return ids;
    }();
    std::vector<ActorId> out;
    for (const ActorId id : picked) {
        bool nested = false;
        const model::Actor* a = model::find_actor(s.controller.document(), id);
        for (std::size_t depth = 0; a != nullptr && a->parent && !nested && depth < 256; ++depth) {
            nested = selected.contains(static_cast<u32>(*a->parent));
            a = model::find_actor(s.controller.document(), *a->parent);
        }
        if (!nested) out.push_back(id);
    }
    return out;
}

// The log keeps every line; the person who clicked also gets a box, as the log is often closed. A selftest
// answers the file dialog itself and gets no box.
void report_result(Shell& s, const Status& done, const fs::path& file) {
    std::string text;
    bool warned = false;
    for (const Diagnostic& d : done.diagnostics()) {
        log(s, log_level(d), d.message);
        warned = warned || d.severity == Severity::Warning;
        text += d.message + "\n";
    }
    if (project_prompts().choose_mesh_file) return;
    if (!done.ok()) {
        const std::wstring message = echo::utf16_from_utf8("The mesh was not exported.\n\n" + text);
        MessageBoxW(GetActiveWindow(), message.c_str(), L"Export mesh", MB_OK | MB_ICONERROR);
        return;
    }
    const std::wstring message = echo::utf16_from_utf8(text + "\nShow the file in its folder?");
    if (MessageBoxW(GetActiveWindow(), message.c_str(), L"Export mesh", MB_YESNO | (warned ? MB_ICONWARNING : MB_ICONINFORMATION)) == IDYES) {
        const std::wstring args = L"/select,\"" + file.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    }
}

void run_export(Shell& s, const std::vector<ActorId>& actors, MeshExportOptions options, const std::string& suggested) {
    if (actors.empty()) {
        log(s, LogLevel::Warning, "Export mesh: select an object first.");
        return;
    }
    const fs::path file = choose_mesh_file(s, suggested);
    if (file.empty()) return;   // the dialog was cancelled
    report_result(s, s.controller.export_mesh_file(actors, options, file, game_folder()), file);
}

void export_one_part(Shell& s, ActorId object, std::size_t part, const std::string& name) {
    run_export(s, {object}, {.keep_world_position = g_keep_position, .every_lod = g_every_lod, .whole_object = true, .part = part}, file_name_from(name));
}

// One row per model of the object and its child objects, each extracting just that model.
void draw_part_items(Shell& s, ActorId object, bool as_menu) {
    const std::vector<ui::EditorController::MeshExportPart> parts = s.controller.mesh_export_parts(object, true);
    if (parts.empty()) kit::TextDisabled("This object draws no model Export mesh can write.");
    for (std::size_t i = 0; i < parts.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const bool clicked = as_menu ? kit::MenuItem(kit::label((parts[i].name + "...").c_str())) : kit::Button(ICON_LC_FILE_OUTPUT " Extract...", kit::Kind::Secondary, kit::Size::Sm);
        if (!as_menu) {
            ImGui::SameLine();
            kit::TextUnformatted(kit::text(parts[i].name.c_str()));
        }
        if (clicked) export_one_part(s, object, i, parts[i].name);
        ImGui::PopID();
    }
}

}  // namespace

MeshExportClickTargets& mesh_export_click_targets() {
    static MeshExportClickTargets targets;
    return targets;
}

void export_selected_meshes(Shell& s, bool keep_position) {
    const std::vector<ActorId> actors = export_targets(s);
    run_export(s, actors, {.keep_world_position = keep_position, .every_lod = g_every_lod}, suggested_name(s, actors));
}

void export_whole_objects(Shell& s) {
    const std::vector<ActorId> roots = top_level_targets(s);
    // At the origin, several objects would lie inside each other.
    const bool keep_position = g_keep_position || roots.size() > 1;
    run_export(s, roots, {.keep_world_position = keep_position, .every_lod = g_every_lod, .whole_object = true}, suggested_name(s, roots));
}

void draw_export_mesh_menu(Shell& s) {
    const bool open = kit::BeginMenu(kit::label(ICON_LC_FILE_OUTPUT "  Export mesh"),
                                      !s.session().is_open()                    ? kit::EnabledIf{false, "why.menu.no_map"}
                                      : s.controller.selection().actors().empty() ? kit::EnabledIf{false, "why.menu.select_first"}
                                                                                  : kit::EnabledIf{});
    // Once open, the item rect is the submenu window's; the closed item's centre stays the one to hover.
    if (!open) mesh_export_click_targets().menu = item_centre();
    if (ImGui::IsItemHovered())
        kit::SetTooltip("Writes the selected props to a .glb for Blender: geometry, both UV sets (UV1 is the lightmap UV),\n"
                          "normals, tangents and the textures, one material per slot named emk2:<material id>:<name>.");
    if (!open) return;
    const bool at_origin = kit::MenuItem(kit::label("At the origin..."));
    mesh_export_click_targets().menu_at_origin = item_centre();
    if (at_origin) export_selected_meshes(s, false);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Every model of each selected object, the object at the file's origin.");
    if (kit::MenuItem(kit::label("With world position..."))) export_selected_meshes(s, true);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Every model of each selected object, at its position, rotation and scale in the level.");
    ImGui::Separator();
    if (kit::MenuItem(kit::label("Whole object as one model..."))) export_whole_objects(s);
    if (ImGui::IsItemHovered())
        kit::SetTooltip("The object's models and its child objects' in one file, placed as the game shows them,\n"
                          "one node per model so a re-import maps each back.");
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const bool one_open = kit::BeginMenu(kit::label("One model"), kit::EnabledIf{picked.size() == 1, "why.menu.select_one"});
    if (!one_open && ImGui::IsItemHovered())
        kit::SetTooltip("Extract one model of the object (or of a child object) on its own: select one object.");
    if (one_open) {
        draw_part_items(s, picked.front(), true);
        ImGui::EndMenu();
    }
    ImGui::Separator();
    kit::Checkbox(kit::label("Keep world position"), &g_keep_position);
    if (ImGui::IsItemHovered()) kit::SetTooltip("For Whole object and One model: keep the level's position and rotation.");
    kit::Checkbox(kit::label("Every LOD"), &g_every_lod);
    if (ImGui::IsItemHovered()) kit::SetTooltip("One node per level of detail, named <name>_LOD<n>. Off: the nearest LOD only.");
    ImGui::EndMenu();
}

void draw_export_mesh_controls(Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const std::size_t count = picked.size();
    kit::BeginDisabled(count == 0, "why.mesh.none_picked");
    char label[64];
    if (count > 1) std::snprintf(label, sizeof label, ICON_LC_FILE_OUTPUT "  Export %zu meshes...", count);
    else std::snprintf(label, sizeof label, ICON_LC_FILE_OUTPUT "  Export mesh...");
    // A card scrolled out of the Inspector skips its items: the button has no rect then, and the Inspector body scrolls
    // the card in first.
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    const bool         submitted = !window->SkipItems;
    const bool         clicked = kit::Button(ui::shown_text(label));
    MeshExportClickTargets& targets = mesh_export_click_targets();
    if (submitted) {
        // Through the card's child window to the scrolling body.
        if (std::exchange(targets.scroll_to_button, false)) ImGui::ScrollToItem(ImGuiScrollFlags_AlwaysCenterY);
        const ImRect& clip = window->InnerClipRect;
        targets.inspector_button = item_centre();
        targets.inspector_clip = ImVec4(clip.Min.x, clip.Min.y, clip.Max.x, clip.Max.y);
    }
    if (clicked) export_selected_meshes(s, g_keep_position);
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip("Writes every model of the selected props to a .glb for Blender, with both UV sets, normals, tangents and textures.");
    ImGui::SameLine();
    kit::Checkbox(kit::label("Keep world position"), &g_keep_position);
    ImGui::SameLine();
    kit::Checkbox(kit::label("Every LOD"), &g_every_lod);
    if (ImGui::IsItemHovered()) kit::SetTooltip("One node per level of detail, named <name>_LOD<n>. Off: the nearest LOD only.");

    kit::BeginDisabled(count == 0, "why.mesh.none_picked");
    if (kit::Button(ICON_LC_FILE_OUTPUT "  Whole object as one model...")) export_whole_objects(s);
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        kit::SetTooltip("The object's models and its child objects' in one file, placed as the game shows them,\n"
                          "one node per model so a re-import maps each back.");
    // Listed only while open: the list walks the level's actors.
    if (count == 1 && kit::TreeNodeEx(kit::label("Models in this object##mesh_export_parts"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
        draw_part_items(s, picked.front(), false);
        ImGui::TreePop();
    }
}

}  // namespace echo::shell
