#include "viewport_bookmarks.hpp"

#include <array>
#include <format>
#include <string>

#include <imgui.h>

#include "opening_view.hpp"
#include "theme.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

std::array<std::array<char, 64>, ui::kBookmarkSlots> g_rename{};

void apply(Shell& s, const ui::CameraPose& pose) {
    render::FlyCamera& camera = s.viewport.camera;
    camera.eye = pose.eye;
    camera.yaw = pose.yaw;
    camera.pitch = pose.pitch;
    camera.speed = pose.speed;
    redraw_viewport(s);
}

}  // namespace

ui::CameraPose viewport_pose(const Shell& s) {
    const render::FlyCamera& camera = s.viewport.camera;
    return {camera.eye, camera.yaw, camera.pitch, camera.speed};
}

void bookmark_view(Shell& s, std::size_t slot) {
    const Status saved = ui::set_bookmark(s.controller, slot, viewport_pose(s));
    for (const Diagnostic& d : saved.diagnostics()) log(s, LogLevel::Warning, d.message);
    if (saved.ok()) {
        log(s, LogLevel::Info, std::format("Saved this view as {}. Press {} over the viewport to come back to it.",
                                           ui::scene_data(s.controller).bookmarks[slot].name, slot + 1));
    }
}

void go_to_bookmark(Shell& s, std::size_t slot) {
    const ui::SceneProjectData& data = ui::scene_data(s.controller);
    if (slot >= data.bookmarks.size() || !data.bookmarks[slot].set) {
        log(s, LogLevel::Info, std::format("Bookmark {} is empty. Press Ctrl+{} over the viewport to save the view there.", slot + 1, slot + 1));
        return;
    }
    apply(s, data.bookmarks[slot].pose);
}

void tick_viewport_bookmarks(Shell& s, bool viewport_has_focus) {
    if (!s.session().is_open()) return;
    ui::note_viewport_camera(s.controller, viewport_pose(s));
    note_view(s);
    if (const std::optional<ui::CameraPose> jump = ui::take_camera_jump(s.controller)) apply(s, *jump);
    if (!viewport_has_focus || ImGui::GetIO().WantTextInput || s.viewport.flying) return;
    for (std::size_t slot = 0; slot < ui::kBookmarkSlots; ++slot) {
        const ImGuiKey key = static_cast<ImGuiKey>(ImGuiKey_1 + static_cast<int>(slot));
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | key)) bookmark_view(s, slot);
        else if (ImGui::IsKeyChordPressed(key)) go_to_bookmark(s, slot);
    }
}

void draw_camera_bookmarks_menu(Shell& s) {
    if (!kit::BeginMenu(kit::label(ICON_LC_BOOKMARK "  Camera bookmarks"), kit::EnabledIf{s.session().is_open(), "why.menu.no_map"})) return;
    item_tooltip("view.bookmarks");
    for (std::size_t slot = 0; slot < ui::kBookmarkSlots; ++slot) {
        const ui::CameraBookmark& b = ui::scene_data(s.controller).bookmarks[slot];
        const std::string text = std::format("{}  {}##bookmark{}", slot + 1, b.set ? b.name : std::string("(empty)"), slot);
        if (!kit::BeginMenu(kit::label(text.c_str()))) continue;
        if (ImGui::IsWindowAppearing()) {
            g_rename[slot].fill('\0');
            std::format_to_n(g_rename[slot].data(), g_rename[slot].size() - 1, "{}", b.name);
        }
        const std::string go_key = std::to_string(slot + 1), save_key = "Ctrl+" + go_key;
        if (kit::MenuItem(kit::label(ICON_LC_LOCATE "  Go here"), kit::opt_text(go_key.c_str()), false, kit::EnabledIf{b.set, "why.menu.bookmark_empty"})) go_to_bookmark(s, slot);
        item_tooltip("view.bookmark.go");
        if (kit::MenuItem(kit::label(ICON_LC_BOOKMARK_PLUS "  Save the current view here"), kit::opt_text(save_key.c_str()))) bookmark_view(s, slot);
        item_tooltip("view.bookmark.save");
        if (ui::scene_data(s.controller).bookmarks[slot].set) {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.f);
            if (kit::CommitText(kit::label("##bookmark_name"), g_rename[slot].data(), g_rename[slot].size(), "Name")) {
                const Status renamed = ui::rename_bookmark(s.controller, slot, g_rename[slot].data());
                for (const Diagnostic& d : renamed.diagnostics()) log(s, LogLevel::Warning, d.message);
            }
            item_tooltip("view.bookmark.name");
        }
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

}  // namespace echo::shell
