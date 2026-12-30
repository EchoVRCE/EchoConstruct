// The new layout's title row and status row.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <lucide_icons.h>
#include <ui/shell_layout.hpp>

#include "agent_server.hpp"
#include "commands.hpp"
#include "cost_meter.hpp"
#include "frame_hooks.hpp"
#include "kit_imgui.hpp"
#include "library_part.hpp"
#include "maps_window.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "ready_lines.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "undo_selection.hpp"
#include "versions.hpp"
#include "wait_time.hpp"

namespace echo::shell {
namespace {

constexpr std::size_t kUndoStepsListed = 100;

const char* needs_map(const Shell& s) { return s.controller.session().is_open() ? nullptr : "Open or make a map first"; }

template <Command C>
void run(Shell& s) {
    run_command(s, C);
}

void file_entries(Shell&, std::vector<MenuEntry>& out) {
    const auto command = [&out](const char* icon, const char* label, void (*run)(Shell&), Command id, const char* (*unavailable)(const Shell&) = nullptr) {
        out.push_back({.icon = icon, .label = label, .run = run, .unavailable = unavailable, .shortcut = command_shortcut_text(id)});
    };
    command(ICON_LC_FILE_PLUS, "New map...", run<Command::NewFromTemplate>, Command::NewFromTemplate);
    command(ICON_LC_FOLDER_OPEN, "Open...", run<Command::OpenProject>, Command::OpenProject);
    out.push_back({});
    command(ICON_LC_SAVE, "Save", run<Command::Save>, Command::Save, needs_map);
    command(nullptr, "Save as...", run<Command::SaveAs>, Command::SaveAs, needs_map);
    command(nullptr, "Save as a template...", run<Command::SaveAsTemplate>, Command::SaveAsTemplate, needs_map);
    out.push_back({.label = "Save a copy for the older EchoConstruct 0.2...", .run = [](Shell&) { request_save_v02_copy(); }, .unavailable = needs_map});
    out.push_back({.icon = ICON_LC_HISTORY, .label = "Versions...", .run = open_versions, .unavailable = needs_map});
    out.push_back({});
    out.push_back({.icon = ICON_LC_SERVER, .label = "Make the game's level files for my server...", .run = open_server_files});
    out.push_back({});
    out.push_back({.icon = ICON_LC_SETTINGS, .label = "Settings...", .run = run<Command::OpenPreferences>});
    command(ICON_LC_CIRCLE_QUESTION_MARK, "Help...", run<Command::Shortcuts>, Command::Shortcuts);
    out.push_back({});
    command(nullptr, "Exit", run<Command::Exit>, Command::Exit);
}

void go_back_to_step(Shell& s, u64 done) {
    const bool all = s.controller.jump_history(static_cast<std::size_t>(done));
    bring_back_selection(s);
    if (!all) message(s, "One of those steps can't be undone, so it stopped there.");
}

// The newest first. A click undoes that step and everything after it.
void undo_entries(Shell& s, std::vector<MenuEntry>& out) {
    if (!s.session().is_open()) return;
    const std::vector<ui::EditorController::HistoryStep> steps = s.controller.history_steps();
    const std::size_t done = static_cast<std::size_t>(std::ranges::count_if(steps, &ui::EditorController::HistoryStep::done));
    if (done == 0) {
        out.push_back({.label = "Nothing to undo yet"});
        return;
    }
    out.push_back({.label = "Undo back to and including"});
    const std::size_t oldest = done - std::min(done, kUndoStepsListed);
    for (std::size_t i = done; i > oldest; --i) out.push_back({.label = steps[i - 1].label, .run_item = go_back_to_step, .item = i - 1});
    if (oldest > 0) out.push_back({.label = "Ctrl+Z goes back even further"});
}

// ---- Search finds the title row's buttons too

template <void (*Go)(Shell&)>
void with_map(Shell& s, u64) {
    if (const char* why = needs_map(s)) message(s, why);
    else Go(s);
}

const SearchSource kSearch([](Shell&, std::vector<SearchRow>& out) {
    constexpr const char* kWhere = "Top of the window";
    out.push_back({ICON_LC_PLAY, "Play", kWhere, with_map<start_play>});
    out.push_back({ICON_LC_PACKAGE, "Export", kWhere, with_map<open_export>});
    out.push_back({ICON_LC_UNDO_2, "Undo", kWhere, with_map<run<Command::Undo>>});
    out.push_back({ICON_LC_REDO_2, "Redo", kWhere, with_map<run<Command::Redo>>});
});

// ---- The status row

const char* hint(Shell& s, const JobView& job) {
    if (game_copy_running()) return "Copying the game's files. File, New map shows how far it is.";
    if (!s.session().is_open()) return "Click New map to start building.";
    if (job.in_game) return "Echo VR shows your map as it was when you pressed Play. To see newer changes, open the arrow beside Stop.";
    if (job.play && (job.running || job.waiting)) return "Echo VR starts by itself when your map is ready. You can keep building until then.";
    if (job.running || job.waiting) return "Your map is being exported. You can keep building meanwhile.";
    if (const OpenPage page = current_page(); !page.id.empty()) return page.id == "screen" ? "Changes show in the map straight away." : "";
    if (details_taken()) return "Enter applies it. Esc cancels.";
    if (library_placing()) return "Click in the map to place it. Hold Shift to place more than one. Esc stops.";
    const ui::Selection& picked = s.controller.selection();
    if (picked.empty() && picked.lights().empty()) return "Click an object to pick it, or drag a box around several. Hold the right mouse button and use WASD to fly.";
    if (s.tool == Tool::Select) return "Drag what you picked to move it. Hold Alt while you drag to make a copy.";
    return "Drag the handles to change what you picked. Hold Alt while you drag to make a copy.";
}

// Returns where it starts.
float draw_job(Shell& s, const JobView& job, const std::string& time_left, float right) {
    std::string doing = job.in_game ? std::string("The game is running") : job.doing;
    if (!time_left.empty()) doing += ", " + time_left;
    const char*       stop = job.in_game ? "Close the game##job" : "Stop##job";
    const float       stop_w = ImGui::CalcTextSize(stop, nullptr, true).x;
    const float       left = std::max(ImGui::GetStyle().WindowPadding.x, right - stop_w - px(10) - ImGui::CalcTextSize(doing.c_str()).x);
    ImGui::SetCursorPosX(left);
    kit::TextUnformatted(ui::shown_text(doing));
    ImGui::SameLine(0.f, px(10));
    if (job.cancelling) kit::TextDisabled("Stopping");
    else if (kit::TextLink(kit::label(stop))) stop_job(s);
    ImGui::SameLine();
    return left;
}

// Ends in dots before `right`; the whole text is in its tooltip then.
void draw_hint(const char* text, float right) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  full = ImGui::CalcTextSize(text).x;
    const float  room = std::max(right - ImGui::GetCursorPosX(), 1.f);
    const ImVec2 size(std::min(full, room), ImGui::GetTextLineHeight());
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, ImVec2(at.x + size.x, at.y + size.y), at.x + size.x, at.x + size.x, text, nullptr, nullptr);
    ImGui::PopStyleColor();
    ImGui::Dummy(size);
    if (full > room && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", text));
}

// How much of the limits the map uses, before `right`. Returns where it starts.
float draw_cost(Shell& s, float right) {
    const CostShare share = cost_share(saved_targets(s).quest);
    if (share.text.empty()) return right;
    right -= ImGui::CalcTextSize(share.text.c_str()).x;
    ImGui::SetCursorPosX(right);
    ImGui::PushStyleColor(ImGuiCol_Text, share.heavy ? tok::warn : tok::text_dim);
    if (kit::TextLink(kit::label((share.text + "###cost").c_str()))) open_window(s, "check_map", "size");
    ImGui::PopStyleColor();
    item_tooltip("title.cost", [&share](std::string_view about) { return std::string(about) + share.numbers; });
    ImGui::SameLine();
    return right - px(20);
}

// While "Show all controls" is on: what the map holds and what is picked.
void draw_counts(Shell& s) {
    const auto say = [](const std::string& text) {
        kit::TextDisabled(ui::shown_text(text));
        ImGui::SameLine(0.f, px(16));
    };
    say(std::to_string(s.session().document().actors.size()) + " objects");
    say(std::to_string(triangles_drawn(s)) + " triangles");
    const ui::Selection& selection = s.controller.selection();
    const std::size_t    picked = selection.actors().size() + selection.lights().size();
    if (picked > 1) say("Picked: " + std::to_string(picked) + " objects");
    else if (s.selected < s.rows.size()) say("Picked: " + s.rows[s.selected].label);
    draw_cost_window(s);
}

}  // namespace

void draw_title_row(Shell& s) {
    const bool    open = s.session().is_open();
    const JobView job = job_view(s);
    const bool    busy = job.running || job.waiting;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(6), 0));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + px(2));

    draw_menu_button(s, "title.file", nullptr, "File", file_entries);
    ImGui::SameLine();
    draw_menu_button(s, "title.window", nullptr, "Window", window_entries);
    ImGui::SameLine();
    kit::BeginDisabled(!open, "why.menu.no_map");
    if (kit::IconButton("Save", ICON_LC_SAVE, "title.save")) save(s);
    ImGui::SameLine();
    ImGui::BeginDisabled(open && !command_enabled(s, Command::Undo));
    if (kit::IconButton("Undo", ICON_LC_UNDO_2, "title.undo")) run_command(s, Command::Undo);
    ImGui::EndDisabled();
    ImGui::SameLine(0.f, 0.f);
    draw_menu_button(s, "title.undo_steps", nullptr, "", undo_entries);
    ImGui::SameLine();
    ImGui::BeginDisabled(open && !command_enabled(s, Command::Redo));
    if (kit::IconButton("Redo", ICON_LC_REDO_2, "title.redo")) redo(s);
    ImGui::EndDisabled();
    kit::EndDisabled();
    if (assistant_connected()) {
        ImGui::SameLine();
        if (kit::IconButton("An assistant is connected##assistant", ICON_LC_BOT, "title.assistant", tool_is_open("assistant"))) open_tool(s, "assistant");
    }
    ImGui::SameLine(0.f, px(16));

    const char* play = busy ? ICON_LC_SQUARE "  Stop###play" : ICON_LC_PLAY "  Play###play";
    static constexpr char export_label[] = ICON_LC_PACKAGE "  Export";
    const float play_w = kit::ButtonWidth(play, kit::Kind::Primary, kit::Size::Sm);
    const float export_w = kit::ButtonWidth(export_label, kit::Kind::Secondary, kit::Size::Sm);
    const float right = ImGui::GetWindowContentRegionMax().x - play_w - px(27 + 6) - export_w;
    const float search_w = px(ImGui::GetWindowWidth() < px(1100) ? 160.f : 250.f);
    const float search_x = right - px(10) - search_w;
    if (open) draw_page_tabs(s, std::max(search_x - ImGui::GetCursorPosX() - px(12), px(60)));
    else kit::TextDisabled("No map open");
    ImGui::SameLine(search_x);
    draw_command_search(s, search_w);

    ImGui::SameLine(right);
    kit::BeginDisabled(!open, "why.menu.no_map");
    if (kit::Button(ui::shown_text(play), kit::Kind::Primary, kit::Size::Sm, busy ? "title.stop" : "title.play")) {
        if (busy) stop_job(s);
        else start_play(s);
    }
    ImGui::SameLine(0.f, 0.f);
    draw_menu_button(s, "title.play_menu", nullptr, "", play_entries);
    ImGui::SameLine();
    if (kit::Button(export_label, kit::Kind::Secondary, kit::Size::Sm, "title.export")) open_export(s);
    kit::EndDisabled();
    ImGui::PopStyleVar();
}

void draw_status_row(Shell& s) {
    kit::PushFont(kit::Font::Status);
    const JobView job = job_view(s);
    const float   start = ImGui::GetCursorPosX();
    float         right = ImGui::GetWindowContentRegionMax().x;
    if (s.session().is_open()) {
        if (const std::size_t problems = things_left(s, saved_targets(s)); problems > 0) {
            char text[64];
            std::snprintf(text, sizeof text, ICON_LC_TRIANGLE_ALERT "  %zu %s###problems", problems, problems == 1 ? "problem" : "problems");
            right -= ImGui::CalcTextSize(text, nullptr, true).x;
            ImGui::SetCursorPosX(right);
            ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
            if (kit::TextLink(kit::label(text))) open_window(s, "check_map");
            ImGui::PopStyleColor();
            item_tooltip("title.problems");
            ImGui::SameLine();
            right -= px(20);
        } else if (!problems_known(s)) {
            static constexpr char kChecking[] = "Checking the map...";
            right -= ImGui::CalcTextSize(kChecking).x;
            ImGui::SetCursorPosX(right);
            kit::TextDisabled(kChecking);
            ImGui::SameLine();
            right -= px(20);
        }
        right = draw_cost(s, right);
        const Wait wait = job_wait(job, saved_targets(s).quest);
        if (job.running || job.waiting) right = draw_job(s, job, wait_shown(wait).words, right) - px(20);
    }
    static constexpr char kLog[] = ICON_LC_TERMINAL "  Log###log";
    right -= ImGui::CalcTextSize(kLog, nullptr, true).x;
    ImGui::SetCursorPosX(right);
    if (kit::TextLink(kit::label(kLog))) open_tool(s, "log");
    item_tooltip("title.log");
    ImGui::SameLine();
    right -= px(20);
    ImGui::SetCursorPosX(start);
    if (s.session().is_open() && show_all_controls()) draw_counts(s);
    draw_hint(hint(s, job), right);
    kit::PopFont();
}

}  // namespace echo::shell
