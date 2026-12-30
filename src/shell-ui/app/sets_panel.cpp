// The Scene panel's Sets (W7-SELECT): one row per set. A click selects the members; the eye and the lock go through
// the Scene list's own hide and lock store (ui::show_set, ui::lock_set). Nothing here is in the level or the export.
#include <cstdio>
#include <format>
#include <string>
#include <utility>

#include <imgui.h>

#include <ui/scene_groups.hpp>
#include <ui/view_hide.hpp>

#include "frame_hooks.hpp"
#include "hierarchy_state.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct Rename {
    std::string set;   // the set being renamed; empty: none
    char        text[65]{};
    bool        focus{};
};
Rename g_rename;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) toast(s, LogLevel::Warning, d.message);
}

void select_members(Shell& s, const std::string& set) {
    const ui::SelectOutcome outcome = ui::selectable_actors(s.controller, ui::set_members(s.controller, set));
    s.controller.select(outcome.ids, ui::SelectMode::Replace);
    toast(s, LogLevel::Info, ui::select_outcome_text(outcome));
}

// What a row asked for; applied after the loop, because it changes the list being drawn.
struct Asked {
    enum class What { None, Select, Show, Hide, Lock, Unlock, Add, TakeOut, Colour, Delete } what{};
    std::string set;
    u8          colour{};
};

void apply(Shell& s, const Asked& asked) {
    ui::EditorController&          c = s.controller;
    const std::span<const ActorId> selection = c.selection().actors();
    switch (asked.what) {
    case Asked::What::None: break;
    case Asked::What::Select: select_members(s, asked.set); break;
    case Asked::What::Show: report(s, ui::show_set(c, asked.set, true)); break;
    case Asked::What::Hide: report(s, ui::show_set(c, asked.set, false)); break;
    case Asked::What::Lock: report(s, ui::lock_set(c, asked.set, true)); break;
    case Asked::What::Unlock: report(s, ui::lock_set(c, asked.set, false)); break;
    case Asked::What::Add: report(s, ui::add_to_set(c, asked.set, selection)); break;
    case Asked::What::TakeOut: report(s, ui::remove_from_set(c, asked.set, selection)); break;
    case Asked::What::Colour: report(s, ui::set_set_colour(c, asked.set, asked.colour)); break;
    case Asked::What::Delete: {
        const Status removed = ui::remove_set(c, asked.set);
        report(s, removed);
        if (removed.ok()) toast(s, LogLevel::Info, "Removed the set " + asked.set + ". Its objects stay where they are.");
        break;
    }
    }
}

void row_menu(Shell& s, const ui::SetView& set, Asked& asked) {
    const bool any = !s.controller.selection().empty();
    if (kit::MenuItem("Add the selection", nullptr, false, kit::EnabledIf{any, "why.menu.select_first"})) asked = {Asked::What::Add, set.name};
    if (kit::MenuItem("Take the selection out", nullptr, false, kit::EnabledIf{any, "why.menu.select_first"})) asked = {Asked::What::TakeOut, set.name};
    ImGui::Separator();
    if (kit::MenuItem("Rename")) {
        g_rename.set = set.name;
        g_rename.focus = true;
        std::snprintf(g_rename.text, sizeof g_rename.text, "%s", set.name.c_str());
    }
    // One literal item per colour, in kSetColours order: the UI inventory and the assistant's parity scan read labels.
    static_assert(ui::kSetColours.size() == 8 && ui::kSetColours.front() == "red" && ui::kSetColours.back() == "grey");
    int colour = -1;
    if (kit::MenuItem("Colour: red", nullptr, set.colour == 0)) colour = 0;
    if (kit::MenuItem("Colour: orange", nullptr, set.colour == 1)) colour = 1;
    if (kit::MenuItem("Colour: yellow", nullptr, set.colour == 2)) colour = 2;
    if (kit::MenuItem("Colour: green", nullptr, set.colour == 3)) colour = 3;
    if (kit::MenuItem("Colour: teal", nullptr, set.colour == 4)) colour = 4;
    if (kit::MenuItem("Colour: blue", nullptr, set.colour == 5)) colour = 5;
    if (kit::MenuItem("Colour: purple", nullptr, set.colour == 6)) colour = 6;
    if (kit::MenuItem("Colour: grey", nullptr, set.colour == 7)) colour = 7;
    if (colour >= 0) asked = {Asked::What::Colour, set.name, static_cast<u8>(colour)};
    ImGui::Separator();
    if (kit::MenuItem("Delete set", nullptr, false, {}, kit::Tone::Error)) asked = {Asked::What::Delete, set.name};
}

void rename_row(Shell& s) {
    ImGui::SetNextItemWidth(-1.f);
    if (std::exchange(g_rename.focus, false)) ImGui::SetKeyboardFocusHere();
    const bool entered = kit::InputText(kit::label("##set_name"), g_rename.text, sizeof g_rename.text, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool cancelled = ImGui::IsKeyPressed(ImGuiKey_Escape);
    if (entered || (!cancelled && ImGui::IsItemDeactivatedAfterEdit())) {
        const Status renamed = ui::rename_set(s.controller, g_rename.set, g_rename.text);
        report(s, renamed);
        if (renamed.ok() || !entered) g_rename.set.clear();
    } else if (cancelled || ImGui::IsItemDeactivated()) {
        g_rename.set.clear();
    }
}

}  // namespace

void draw_sets_group(Shell& s) {
    if (!s.session().is_open()) return;
    if (!kit::CollapsingHeader("Sets")) return;
    Asked asked;
    int   id = 0;
    for (const ui::SetView& set : ui::scene_sets(s.controller)) {
        ImGui::PushID(id++);
        if (g_rename.set == set.name) {
            rename_row(s);
            ImGui::PopID();
            continue;
        }
        const std::string label = std::format("{}  ({})", set.name, set.members);
        kit::ListRowOpts  opts;
        opts.trailing = ui::shown_text(ui::kSetColours[set.colour].data());
        if (kit::ListRow("##set", ui::shown_text(label.c_str()), opts)) asked = {Asked::What::Select, set.name};
        if (ImGui::BeginPopupContextItem("##set_menu")) {
            row_menu(s, set, asked);
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        if (kit::IconButton("Show or hide the set##eye", set.shown ? ICON_LC_EYE : ICON_LC_EYE_OFF, "sets.eye", !set.shown)) {
            asked = {set.shown ? Asked::What::Hide : Asked::What::Show, set.name};
        }
        ImGui::SameLine();
        if (kit::IconButton("Lock or unlock the set##lock", set.locked ? ICON_LC_LOCK : ICON_LC_LOCK_OPEN, "sets.lock", set.locked)) {
            asked = {set.locked ? Asked::What::Unlock : Asked::What::Lock, set.name};
        }
        ImGui::PopID();
    }
    const char* const no_selection = s.controller.selection().empty() ? "Select the objects for the set first." : nullptr;
    if (kit::Button("New set from selection", kit::Kind::Secondary, kit::Size::Sm, "sets.new", ui::shown_text(no_selection))) {
        const Result<std::string> made = ui::make_set(s.controller, s.controller.selection().actors());
        if (made.has_value()) {
            g_rename.set = made.value();
            g_rename.focus = true;
            std::snprintf(g_rename.text, sizeof g_rename.text, "%s", made.value().c_str());
        }
        for (const Diagnostic& d : made.diagnostics()) toast(s, LogLevel::Warning, d.message);
    }
    apply(s, asked);
}

}  // namespace echo::shell
