// The Ctrl+K palette: every command, panel and Add catalog row, found by typing. Picking a row runs exactly what the
// menu, the toolbar or the Add menu run (run_command, show_panel, run_add). The index is built on first open.
// In the new frame the query field sits in the top bar (draw_command_search) and the results drop below it; in
// classic, Ctrl+K opens the same results with their own field near the top of the window.
#include <algorithm>
#include <cfloat>
#include <span>
#include <string_view>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <ui/name_rank.hpp>

#include "add_catalog.hpp"
#include "alloc_counter.hpp"
#include "commands.hpp"
#include "feedback_probe.hpp"
#include "command_hooks.hpp"
#include "frame_hooks.hpp"
#include "panels.hpp"
#include "polish_probe.hpp"
#include "search_box.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "user_intent.hpp"

namespace echo::shell {

// The row Enter or a click accepted, as palette_accepted checks it.
struct PaletteEntry {
    Command command;
};

namespace {

u64     g_accepted_frame = ~0ull;   // intent_frame() of the last accept
Command g_accepted_command{};

enum class EntryKind : u8 { Command, Panel, Add };

struct Entry {
    EntryKind   kind{};
    const char* label{};
    const char* shortcut{};
    Command     command{};
    const char* panel_id{};
    AddItem     add{};
    const ExtCommand* ext{};   // a Command row registered through command_hooks.hpp; `command` is unused
    const AddRow*     add_row{};   // an Add row registered through AddRowRegistration; `add` is unused
};

constexpr int kVisibleRows = 10;

struct Palette {
    std::vector<Entry> index;
    std::vector<int>   matches;   // into index; reserved to the index size, so filtering never allocates
    // Each match's enabled state, taken when the matches change: command_enabled may allocate, so not per frame.
    std::vector<u8>    enabled;
    std::vector<const char*> off_reasons;   // the gate's reason per disabled command match, shown as its tooltip
    std::vector<std::string> ext_off_text;  // off_reasons' storage for registered commands; reserved, so it never moves
    bool               enabled_stale{true};
    char               query[128]{};
    bool               open{};
    bool               level_open{};   // panels and Add rows need a level; without one only commands match
    bool               focus_field{};
    int                selected{};
    bool               scroll_to_selected{};
    int                anchor_frame{-10};   // the frame the top bar last drew the field
    ImVec2             anchor_pos{};
    float              anchor_width{};
    bool               field_active{};
    int                focus_frame{-10};   // the frame the top bar's field last asked for the keyboard
};

// A keyboard focus request lands on the field a frame or two after it is made.
constexpr int kFocusLandFrames = 3;

Palette g_palette;
bool    g_no_focus_mutant = false;

const char* kind_hint(EntryKind kind) {
    switch (kind) {
        case EntryKind::Command: return "Command";
        case EntryKind::Panel:   return "Panel";
        case EntryKind::Add:     return "Add";
    }
    return "";
}

void build_index() {
    if (!g_palette.index.empty()) return;
    for (const CommandInfo& c : command_table()) {
        if (c.id == Command::OpenCommandSearch) continue;
        g_palette.index.push_back({.kind = EntryKind::Command, .label = c.label, .shortcut = c.shortcut, .command = c.id});
    }
    for (const ExtPaletteRow& row : ext_palette_rows())
        g_palette.index.push_back({.kind = EntryKind::Command, .label = row.label, .shortcut = row.shortcut, .ext = row.command});
    for (const PanelSpec* p : registered_panels())
        if (p->title != nullptr) g_palette.index.push_back({.kind = EntryKind::Panel, .label = p->title, .panel_id = p->id});
    for (const AddEntry& a : kAddCatalog) g_palette.index.push_back({.kind = EntryKind::Add, .label = a.label, .add = a.id});
    for (const AddRow& r : registered_add_rows())
        g_palette.index.push_back({.kind = EntryKind::Add, .label = add_row_label(r), .add_row = &r});
    g_palette.matches.reserve(g_palette.index.size());
    g_palette.enabled.reserve(g_palette.index.size());
    g_palette.off_reasons.reserve(g_palette.index.size());
    g_palette.ext_off_text.reserve(g_palette.index.size());
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool starts_with_ci(std::string_view text, std::string_view prefix) {
    if (prefix.size() > text.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i)
        if (lower(text[i]) != lower(prefix[i])) return false;
    return true;
}

bool contains_ci(std::string_view text, std::string_view word) {
    for (std::size_t at = 0; at + word.size() <= text.size(); ++at)
        if (starts_with_ci(text.substr(at), word)) return true;
    return false;
}

// Every space-separated word of the query appears in the label (or in the row's kind: "panel", "add").
bool matches_query(const Entry& e, std::string_view query) {
    const std::string_view label = e.label;
    const std::string_view kind = kind_hint(e.kind);
    for (std::size_t at = 0; at < query.size();) {
        if (query[at] == ' ') {
            ++at;
            continue;
        }
        const std::size_t end = std::min(query.find(' ', at), query.size());
        const std::string_view word = query.substr(at, end - at);
        if (!contains_ci(label, word) && !starts_with_ci(kind, word)) return false;
        at = end;
    }
    return true;
}

// The best names first (ui::name_rank); among equals the index order (commands, panels, Add rows).
void refilter() {
    const std::string_view query = g_palette.query;
    g_palette.matches.clear();
    // a pass per rank: a stable sort would allocate
    for (const int rank : {ui::kExactName, ui::kNameBegins, ui::kWordsBegin, ui::kOtherMatch}) {
        for (int i = 0; i < static_cast<int>(g_palette.index.size()); ++i) {
            const Entry& e = g_palette.index[i];
            if (!g_palette.level_open && e.kind != EntryKind::Command) continue;
            if (ui::name_rank(e.label, query) == rank && matches_query(e, query)) g_palette.matches.push_back(i);
        }
    }
    g_palette.selected = 0;
    g_palette.scroll_to_selected = true;
    g_palette.enabled_stale = true;
}

// Why a registered command cannot run now; "" when it can.
std::string ext_off_reason(const Shell& s, const ExtCommand& command) {
    return command.unavailable != nullptr ? command.unavailable(s) : std::string();
}

bool entry_enabled(Shell& s, const Entry& e) {
    if (e.ext != nullptr) return ext_off_reason(s, *e.ext).empty();
    return e.kind != EntryKind::Command || command_enabled(s, e.command);
}

void close_palette() {
    g_palette.open = false;
    g_palette.focus_field = false;
    g_palette.query[0] = '\0';
    refilter();
}

void run_entry(Shell& s, const Entry& e) {
    close_palette();
    switch (e.kind) {
        case EntryKind::Command:
            if (e.ext != nullptr) e.ext->run(s);
            // The intent form runs every command; Solve lighting (slow) also needs this frame's accepted entry.
            else run_command(s, e.command, palette_accepted(PaletteEntry{e.command}));
            break;
        case EntryKind::Panel:   show_panel(e.panel_id); break;
        case EntryKind::Add:
            if (e.add_row != nullptr) (void)run_registered_add(s, *e.add_row);
            else run_add(s, e.add);
            break;
    }
}

void sync_level(Shell& s) {
    const bool level_open = s.session().is_open();
    if (level_open == g_palette.level_open) return;
    g_palette.level_open = level_open;
    if (g_palette.open) refilter();
}

void open_palette(bool focus_field) {
    build_index();
    if (!g_palette.open) refilter();
    g_palette.open = true;
    g_palette.focus_field = focus_field && !g_no_focus_mutant;
}

void draw_results(Shell& s, const Entry*& picked) {
    if (g_palette.enabled_stale) {
        g_palette.enabled.clear();
        g_palette.off_reasons.clear();
        g_palette.ext_off_text.clear();
        for (int i : g_palette.matches) {
            const Entry& e = g_palette.index[i];
            const bool   on = entry_enabled(s, e);
            g_palette.enabled.push_back(on ? 1 : 0);
            const char* why = nullptr;
            if (!on && e.ext != nullptr) why = g_palette.ext_off_text.emplace_back(ext_off_reason(s, *e.ext)).c_str();
            else if (!on && e.kind == EntryKind::Command) why = command_off_reason(s, e.command);
            g_palette.off_reasons.push_back(why);
        }
        g_palette.enabled_stale = false;
    }
    const float row_h = ImGui::GetFrameHeight();
    const int   rows = g_palette.matches.empty() ? 3 : std::min(static_cast<int>(g_palette.matches.size()), kVisibleRows);
    ImGui::BeginChild("##palette_results", ImVec2(0.f, rows * row_h + ImGui::GetStyle().WindowPadding.y));
    if (g_palette.matches.empty()) {
        kit::EmptyState(ICON_LC_SEARCH, "Nothing matches", "Try another word, or fewer words.");
    } else {
        if (g_palette.scroll_to_selected) {
            const float y = g_palette.selected * row_h;
            if (y < ImGui::GetScrollY()) ImGui::SetScrollY(y);
            else if (y + row_h > ImGui::GetScrollY() + ImGui::GetWindowHeight()) ImGui::SetScrollY(y + row_h - ImGui::GetWindowHeight());
            g_palette.scroll_to_selected = false;
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_palette.matches.size()), row_h);
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const Entry& e = g_palette.index[g_palette.matches[row]];
                ImGui::PushID(row);
                const bool enabled = g_palette.enabled[row] != 0;
                const char* keys = e.kind == EntryKind::Command && e.ext == nullptr ? command_shortcut_text(e.command) : e.shortcut;
                const char* shortcut = keys != nullptr && keys[0] != '\0' ? keys : nullptr;
                if (kit::MenuItem(ui::shown_text(e.label), ui::shown_text(shortcut), false, kit::EnabledIf{enabled, "why.menu.command_off", ui::shown_text(g_palette.off_reasons[row])}, kit::Tone::Neutral, ui::shown_text(kind_hint(e.kind)))) picked = &e;
                if (row == g_palette.selected)
                    ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), tok::accent,
                                                        px(kit::size::r_field), 0, px(1));
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
}

void handle_keys(Shell& s, const Entry*& picked) {
    const int count = static_cast<int>(g_palette.matches.size());
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close_palette();
        return;
    }
    if (count == 0) return;
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        g_palette.selected = (g_palette.selected + 1) % count;
        g_palette.scroll_to_selected = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        g_palette.selected = (g_palette.selected + count - 1) % count;
        g_palette.scroll_to_selected = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
        const Entry& e = g_palette.index[g_palette.matches[std::min(g_palette.selected, count - 1)]];
        if (entry_enabled(s, e)) picked = &e;
    }
}

}  // namespace

void open_command_search(Shell& s) {
    if (new_layout()) return focus_search_box(s);
    sync_level(s);
    open_palette(true);
}

void draw_command_search(Shell& s, float width) {
    if (new_layout()) return draw_search_box(s, width);
    sync_level(s);
    const ImGuiID field = ImGui::GetID("##command_search");
    const bool    was_active = ImGui::GetActiveID() == field;
    if (g_palette.focus_field && !was_active) {
        ImGui::SetKeyboardFocusHere();
        g_palette.focus_frame = ImGui::GetFrameCount();
    }
    g_palette.focus_field = false;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemWidth(width);
    const bool changed = kit::SearchField("##command_search", g_palette.query, sizeof g_palette.query,
                                          "Search for anything", "Ctrl+K");
    const bool active = ImGui::GetActiveID() == field;
    if (active && !g_palette.open) open_palette(false);   // a click: the field already has the keyboard
    if (changed) refilter();
    g_palette.anchor_frame = ImGui::GetFrameCount();
    g_palette.anchor_pos = ImVec2(at.x, at.y + ImGui::GetFrameHeight() + px(4));
    g_palette.anchor_width = width;
    g_palette.field_active = active || was_active;
}

void draw_command_palette(Shell& s) {
    if (new_layout()) return draw_search_results(s);
    if (!g_palette.open) return;
    sync_level(s);
    const bool counting = feedback_probe::counting_allocations();
    if (counting) alloc_count_begin();
    const bool           anchored = g_palette.anchor_frame >= ImGui::GetFrameCount() - 1;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = anchored ? std::max(g_palette.anchor_width, px(420)) : std::min(px(560), vp->WorkSize.x - px(32));
    const ImVec2 pos = anchored ? g_palette.anchor_pos
                                : ImVec2(vp->WorkPos.x + (vp->WorkSize.x - width) * 0.5f, vp->WorkPos.y + px(48));
    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.f), ImVec2(width, FLT_MAX));
    if (!anchored && g_palette.focus_field) ImGui::SetNextWindowFocus();
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNavInputs |
                                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove;
    // Anchored, the palette is the top bar field's dropdown: focusing it as it appears would cancel the
    // field's keyboard request made earlier in the same frame.
    const ImGuiWindowFlags flags = anchored ? kFlags | ImGuiWindowFlags_NoFocusOnAppearing : kFlags;
    const Entry* picked = nullptr;
    if (kit::Begin(kit::label("Search commands###CommandPalette"), nullptr, flags)) {
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        if (!anchored) {
            if (g_palette.focus_field) {
                ImGui::SetKeyboardFocusHere();
                g_palette.focus_field = false;
            }
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (kit::SearchField("##palette_query", g_palette.query, sizeof g_palette.query,
                                 "Search for anything", "Ctrl+K"))
                refilter();
        }
        draw_results(s, picked);
        const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        const bool hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
        if (focused || (anchored && g_palette.field_active)) handle_keys(s, picked);
        const bool focus_landing = ImGui::GetFrameCount() - g_palette.focus_frame <= kFocusLandFrames;
        const bool keep = anchored ? g_palette.field_active || focused || hovered || focus_landing : focused || g_palette.focus_field;
        if (!keep && picked == nullptr) close_palette();
    }
    ImGui::End();
    if (counting) feedback_probe::add_allocations(alloc_count_end());
    if (picked != nullptr) {
        g_accepted_frame   = intent_frame();
        g_accepted_command = picked->command;
        run_entry(s, *picked);
    }
}

namespace feedback_probe {

}  // namespace feedback_probe

UserIntent palette_accepted(const PaletteEntry& entry) {
    if (g_accepted_frame != intent_frame() || g_accepted_command != entry.command) return UserIntent();
    return UserIntent(SolveOrigin::Palette, g_accepted_frame);
}

}  // namespace echo::shell
