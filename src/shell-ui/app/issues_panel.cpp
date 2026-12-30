#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/finding_text.hpp>
#include <ui/fix_catalog.hpp>

#include "add_popup.hpp"
#include "bake_ui.hpp"
#include "commands.hpp"
#include "graph_panel.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

std::string g_issues_mutant;
ui::PreflightIntent g_intent = ui::PreflightIntent::Export;   // shared by the drawer, Checks and the status bar

struct RowCache {
    bool                   valid{};
    bool                   open{};
    std::size_t            rebuild{};
    std::vector<ui::Issue> reported;   // c.issues() as they were when the rows were built
    std::vector<IssueRow>  rows;
};
// One per intent: the Problems drawer and Publish › Checks may ask for different ones in the same frame.
std::array<RowCache, 2> g_rows;
std::size_t             g_rows_generation = 0;

bool           g_probe_on = false;
IssueListProbe g_probe;

bool same_issue(const ui::Issue& a, const ui::Issue& b) {
    return a.severity == b.severity && a.actor == b.actor && a.code == b.code && a.message == b.message
           && a.details == b.details && a.go_to == b.go_to;
}

// The table's title, whose "{object}" the finding shows as a name.
bool shows_title(const ui::PreflightFinding& f) {
    const std::string_view title = ui::finding_text(f.code).title;
    const std::size_t      slot = title.find('{');
    if (slot == std::string::npos) return f.message == title;
    return f.message.starts_with(title.substr(0, slot)) && f.message.ends_with(title.substr(title.rfind('}') + 1));
}

IssueRow row_of(const ui::PreflightFinding& f, const model::Document& doc) {
    IssueRow row{f.severity, f.code, f.message, f.hint, f.details, f.actors, f.go_to};
    row.retitled = !f.details.empty() && shows_title(f);
    row.graph    = f.graph;
    row.node     = f.node;
    row.gone     = !f.actors.empty()
               && std::ranges::none_of(f.actors, [&doc](ActorId id) { return model::find_actor(doc, id) != nullptr; });
    if (f.fix != ui::PreflightFix::None && g_issues_mutant != "drop-fix") {
        row.fix = f;
        row.fix_label = !f.fix_label.empty() ? f.fix_label : ui_text_or("fix." + std::string(ui::preflight_fix_id(f.fix)), "Fix");
        if (f.alt_fix != ui::PreflightFix::None) {
            row.alt_fix = ui::as_alt_fix(f);
            row.alt_fix_label = row.alt_fix->fix_label.empty() ? std::string("Fix another way") : row.alt_fix->fix_label;
        }
    }
    // a failed Play or Export that hit the missing compiler offers the same one-click install as the gate
    if (!row.fix && f.code == "SCR.TOOLCHAIN.MISSING" && g_issues_mutant != "drop-fix") {
        const ui::PreflightFinding install = ui::install_compiler_finding();
        if (install.fix != ui::PreflightFix::None) {
            row.fix       = install;
            row.fix_label = install.fix_label;
        }
    }
    return row;
}

std::size_t severity_index(Severity s) { return static_cast<std::size_t>(s); }

ImU32 severity_colour(Severity s) {
    switch (s) {
        case Severity::Blocking: return tok::error;
        case Severity::Warning: return tok::warn;
        case Severity::Info: return tok::info;
    }
    return tok::text;
}

const char* severity_icon(Severity s) {
    switch (s) {
        case Severity::Blocking: return ICON_LC_CIRCLE_X;
        case Severity::Warning: return ICON_LC_TRIANGLE_ALERT;
        case Severity::Info: return ICON_LC_INFO;
    }
    return ICON_LC_INFO;
}

bool contains_folded(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    const auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != text.end();
}

bool matches(const IssueRow& row, std::string_view needle) {
    return contains_folded(row.message, needle) || contains_folded(row.code, needle) || contains_folded(row.hint, needle)
           || std::ranges::any_of(row.details, [needle](const std::string& line) { return contains_folded(line, needle); });
}

void show_me(Shell& s, std::span<const ActorId> actors) {
    s.controller.select(actors, ui::SelectMode::Replace);
    frame_selection(s);
}

bool fix_is(const IssueRow& row, ui::PreflightFix fix) { return row.fix && row.fix->fix == fix; }

bool can_go_to(const IssueRow& row) {
    if (row.go_to.empty() || (row.go_to == "Graph" && !row.graph.empty())) return false;   // Open graph does it
    if (fix_is(row, ui::PreflightFix::SelectAndFrame) && (row.go_to == "Select" || row.go_to == "Inspector")) return false;
    return (row.go_to != "Select" && row.go_to != "Inspector") || !row.actors.empty();
}

void go_to(Shell& s, const IssueRow& row) {
    if (row.go_to == "map_name") {
        focus_level_name_field();
    } else if (row.go_to == "Select") {
        show_me(s, row.actors);
        show_panel("Hierarchy");
    } else if (row.go_to == "Inspector") {
        s.controller.select(row.actors, ui::SelectMode::Replace);
        show_panel("Inspector");
    } else {
        show_panel(row.go_to == "Graph" ? "graph" : row.go_to);
    }
}

std::string copy_text(const IssueRow& row) {
    std::string text = row.code + "\n" + row.message;
    for (const std::string& line : row.details) text += "\n" + line;
    if (!row.hint.empty()) text += "\n" + row.hint;
    return text;
}

void report_fix(Shell& s, const Status& done) {
    if (!done.ok()) log(s, LogLevel::Warning, done.diagnostics().front().message);
}

// ── The list's row layout ──────────────────────────────────────────────────────────────────────

float g_button_h = 0.f;   // a small kit button's height, learned from the first one drawn
constexpr const char* kGoneReason = "The object is gone; Check again";

float button_h() { return g_button_h > 0.f ? g_button_h : px(kit::size::button_sm_h); }
float icon_column() { return px(24.f); }
float row_pad() { return px(6.f); }

// Places the row's buttons left to right, wrapping at `width`. `s` set: draws them too, and `*fixed` turns true when
// a fix ran (the rows are stale from then on). Returns the lines the buttons take.
int row_actions(Shell* s, const IssueRow& row, float width, bool* fixed) {
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    int   lines = 1;
    float x = 0.f;
    const auto place = [&](const char* label, kit::Kind kind) {
        const float w = kit::ButtonWidth(label, kind, kit::Size::Sm);
        if (x > 0.f && x + gap + w > width) {
            ++lines;
            x = 0.f;
        } else if (x > 0.f) {
            x += gap;
            if (s) ImGui::SameLine();
        }
        x += w;
        return s != nullptr;
    };
    const auto learn = [] { g_button_h = ImGui::GetItemRectSize().y; };
    const char* gone = row.gone ? kGoneReason : nullptr;
    if (row.fix && place(row.fix_label.c_str(), kit::Kind::Primary)) {
        if (kit::Button(ui::shown_text(row.fix_label.c_str()), kit::Kind::Primary, kit::Size::Sm, "issues.fix", ui::shown_text(gone))) {
            report_fix(*s, apply_preflight_fix(*s, *row.fix));
            *fixed = true;
        }
        learn();
        if (g_probe_on) ++g_probe.fixes_drawn;
    }
    // BAKE.FALLBACK: the job shipped simpler lighting because no bake could run.
    if (row.code == ui::kFallbackCode && place("Try again", kit::Kind::Primary)) {
        const char* cannot = ui::machine_can_bake() ? nullptr : "This PC's graphics card has no ray tracing, so it can't finish the lighting.";
        if (kit::Button("Try again", kit::Kind::Primary, kit::Size::Sm, nullptr, ui::shown_text(cannot)) && s->bake) {
            if (const Status started = s->bake->request({bakes::BakeQuality::Final, ui::BakeReason::Manual}); !started.ok())
                log(*s, LogLevel::Warning, "The lighting could not be started: " + started.diagnostics().front().message);
        }
    }
    if (row.alt_fix && place(row.alt_fix_label.c_str(), kit::Kind::Secondary)) {
        if (kit::Button(ui::shown_text(row.alt_fix_label.c_str()), kit::Kind::Secondary, kit::Size::Sm, "issues.fix")) {
            report_fix(*s, apply_preflight_fix(*s, *row.alt_fix));
            *fixed = true;
        }
    }
    const bool fix_shows = fix_is(row, ui::PreflightFix::SelectAndFrame);
    if (!row.actors.empty() && !fix_shows && place("Show me", kit::Kind::Tertiary)) {
        if (kit::Button("Show me", kit::Kind::Tertiary, kit::Size::Sm, "issues.show_me", ui::shown_text(gone))) show_me(*s, row.actors);
    }
    const bool fix_opens = fix_is(row, ui::PreflightFix::OpenGraphNode);
    if (!row.graph.empty() && !fix_opens && place("Open graph", kit::Kind::Tertiary)) {
        if (kit::Button("Open graph", kit::Kind::Tertiary, kit::Size::Sm, "issues.open_graph")) graph_panel_focus(row.graph, row.node);
    }
    if (can_go_to(row) && place("Go to", kit::Kind::Tertiary)) {
        if (kit::Button("Go to", kit::Kind::Tertiary, kit::Size::Sm, "issues.go_to")) go_to(*s, row);
    }
    if (place("Copy details", kit::Kind::Tertiary)) {
        if (kit::Button("Copy details", kit::Kind::Tertiary, kit::Size::Sm, "issues.copy")) ImGui::SetClipboardText(copy_text(row).c_str());
        learn();
    }
    return lines;
}

float text_h(std::string_view text, float width) {
    return ImGui::CalcTextSize(text.data(), text.data() + text.size(), false, width).y;
}

float row_height(const IssueRow& row, float text_w) {
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    float h = text_h(row.message, text_w);
    if (row.retitled) h += spacing + text_h(row.details.front(), text_w);
    if (!row.hint.empty()) h += spacing + text_h(row.hint, text_w);
    const int lines = row_actions(nullptr, row, text_w, nullptr);
    h += spacing + lines * button_h() + (lines - 1) * spacing;
    return h + 2.f * row_pad();
}

float header_h() { return ImGui::GetTextLineHeight() + 2.f * row_pad(); }

const char* group_name(Severity s) {
    switch (s) {
        case Severity::Blocking: return "Blocking";
        case Severity::Warning: return "Warnings";
        case Severity::Info: return "Info";
    }
    return "";
}

// A group's header line at the cursor: the severity's icon and name, and how many of its rows are shown.
void draw_group_header(Severity severity, std::size_t shown) {
    const ImVec2 top = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + row_pad()));
    ImGui::PushStyleColor(ImGuiCol_Text, severity_colour(severity));
    kit::Text(kit::format("%s %s", severity_icon(severity), group_name(severity)));
    ImGui::PopStyleColor();
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%zu", shown));
}

void dim_wrapped(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextUnformatted(kit::gated_text(text.data(), text.data() + text.size()));
    ImGui::PopStyleColor();
}

// One row at the cursor; true when a fix ran.
bool draw_row(Shell& s, const IssueRow& row, float text_w) {
    const ImVec2 top = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + row_pad()));
    ImGui::PushStyleColor(ImGuiCol_Text, severity_colour(row.severity));
    kit::TextUnformatted(kit::text(severity_icon(row.severity)));
    ImGui::PopStyleColor();
    ImGui::SameLine(icon_column());
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + text_w);
    ImGui::BeginGroup();
    kit::TextUnformatted(kit::text(row.message.c_str()));
    if (row.retitled) dim_wrapped(row.details.front());
    if (!row.hint.empty()) dim_wrapped(row.hint);
    ImGui::EndGroup();
    ImGui::PopTextWrapPos();
    if (click_rect_recording()) record_click_rect("problems.row." + row.code);
    if (ImGui::IsItemClicked()) open_issue_row(s, row);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        ImGui::BeginTooltip();
        kit::PushFont(kit::Font::Mono);
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.f);
        kit::TextUnformatted(kit::text(row.code.c_str()));
        for (const std::string& line : row.details) kit::TextUnformatted(kit::text(line.c_str()));
        ImGui::PopTextWrapPos();
        kit::PopFont();
        ImGui::EndTooltip();
    }
    bool fixed = false;
    row_actions(&s, row, text_w, &fixed);
    ImGui::EndGroup();
    return fixed;
}

// ── The Problems drawer ────────────────────────────────────────────────────────────────────────

IssueList g_problems;

void filter_toggle(IssueList& list, Severity severity, const char* tooltip_key) {
    bool& on = list.filter.show[severity_index(severity)];
    char  label[48];
    std::snprintf(label, sizeof label, "%s %zu###sev%zu", severity_icon(severity), list.counts[severity_index(severity)], severity_index(severity));
    if (kit::SegmentButton(ui::shown_text(label), on)) on = !on;
    item_tooltip(tooltip_key);
}

IssueList& drawer_list(Shell& s) {
    g_problems.intent = g_intent;
    prepare_issue_list(s, g_problems);
    return g_problems;
}

void draw_issues(Shell& s) {
    const bool open = s.session().is_open();
    if (open) {
        if (kit::Button("Check again", kit::Kind::Secondary, kit::Size::Sm, "issues.check_again")) {
            preflight_findings(s, g_intent, export_map_name_view(s), true);
        }
        ImGui::SameLine();
        kit::BeginSegmented("##issues_intent");
        if (kit::SegmentButton("Export", g_intent == ui::PreflightIntent::Export)) g_intent = ui::PreflightIntent::Export;
        if (kit::SegmentButton("Play", g_intent == ui::PreflightIntent::Play)) g_intent = ui::PreflightIntent::Play;
        kit::EndSegmented();
        ImGui::SameLine();
    }
    IssueList& list = drawer_list(s);
    if (!open && list.rows->empty()) {
        ImGui::NewLine();
        empty_hint(ICON_LC_CIRCLE_CHECK, ui_text("issues.empty"));
        return;
    }
    draw_problems(s, list);
}

}  // namespace

void draw_problems(Shell& s, IssueList& list) {
    list.intent = g_intent;
    prepare_issue_list(s, list);
    if (!s.session().is_open() && list.rows->empty()) {
        kit::EmptyState(ICON_LC_LIST_CHECKS, ui::shown_text(ui_text("checks.no_level")), nullptr);
        return;
    }
    kit::BeginSegmented("##issues_severity");
    filter_toggle(list, Severity::Blocking, "issues.filter.errors");
    filter_toggle(list, Severity::Warning, "issues.filter.warnings");
    filter_toggle(list, Severity::Info, "issues.filter.info");
    kit::EndSegmented();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(std::min(px(260.f), ImGui::GetContentRegionAvail().x));
    kit::InputTextWithHint(kit::label("##issue_search"), ICON_LC_SEARCH " Search", list.filter.search, sizeof list.filter.search);
    item_tooltip("issues.search");
    prepare_issue_list(s, list);   // the toggles and the search may have changed the filter

    if (list.rows->empty()) {
        empty_hint(ICON_LC_CIRCLE_CHECK, ui_text("issues.clean"));
        return;
    }
    if (list.shown.empty()) {
        empty_hint(ICON_LC_SEARCH, ui_text("issues.no_match"));
        return;
    }
    draw_issue_list(s, list);
}

namespace {

const PanelRegistration kIssuesPanel{{
    .id = "Issues",
    .title = "Problems",
    .icon = ICON_LC_TRIANGLE_ALERT,
    .slot = DockSlot::Bottom,
    .order = 2,
    .body = draw_issues,
}};

}  // namespace

void open_issue_row(Shell& s, const IssueRow& row) {
    if (row.gone) return;
    if (!row.actors.empty()) {
        show_me(s, row.actors);
    } else if (!row.graph.empty()) {
        graph_panel_focus(row.graph, row.node);
    }
}

const std::vector<IssueRow>& issue_rows(Shell& s, ui::PreflightIntent intent) {
    const std::vector<ui::PreflightFinding>& findings = preflight_findings(s, intent, export_map_name_view(s), false);
    const std::span<const ui::Issue> reported = s.controller.issues();
    RowCache& cache = g_rows[static_cast<std::size_t>(intent)];
    // Closing the level empties the findings without a rebuild, so `open` is part of the key.
    const bool open = s.session().is_open();
    const bool same = cache.valid && cache.open == open && cache.rebuild == preflight_rebuilds()
                      && std::ranges::equal(cache.reported, reported, same_issue);
    if (same) return cache.rows;
    cache.valid = true;
    cache.open = open;
    cache.rebuild = preflight_rebuilds();
    cache.reported.assign(reported.begin(), reported.end());
    cache.rows.clear();
    const model::Document& doc = s.session().document();
    for (const ui::PreflightFinding& f : ui::problem_list(findings, reported, doc)) {
        IssueRow row = row_of(f, doc);
        if (row.severity == Severity::Warning && ui::finding_text(row.code).note) row.severity = Severity::Info;   // nobody can fix it here
        cache.rows.push_back(std::move(row));
    }
    std::ranges::stable_sort(cache.rows, std::greater{}, &IssueRow::severity);
    ++g_rows_generation;
    return cache.rows;
}

std::size_t issue_rows_generation() { return g_rows_generation; }

std::size_t problems_blocking(Shell& s) { return drawer_list(s).counts[severity_index(Severity::Blocking)]; }

ui::PreflightIntent problems_intent() { return g_intent; }
void                set_problems_intent(ui::PreflightIntent intent) { g_intent = intent; }

void open_problems_panel() { show_panel(new_frame() ? "Checks" : "Issues"); }

void draw_problems_status_item(Shell& s) {
    if (!s.session().is_open()) return;
    const IssueList&  list = drawer_list(s);
    const std::size_t blocking = list.counts[severity_index(Severity::Blocking)];
    const std::size_t problems = blocking + list.counts[severity_index(Severity::Warning)];
    if (problems == 0) return;
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, blocking > 0 ? tok::error : tok::warn);
    kit::Text(kit::format("%s %zu problem%s", severity_icon(blocking > 0 ? Severity::Blocking : Severity::Warning), problems, problems == 1 ? "" : "s"));
    ImGui::PopStyleColor();
    if (ImGui::IsItemClicked()) open_problems_panel();
    item_tooltip("status.problems");
}

void prepare_issue_list(Shell& s, IssueList& list) {
    list.rows = &issue_rows(s, list.intent);
    if (list.generation == g_rows_generation && list.filtered_by == list.filter) return;
    list.generation = g_rows_generation;
    list.filtered_by = list.filter;
    list.counts = {};
    list.shown_counts = {};
    list.safe_fixes = 0;
    list.shown.clear();
    const std::string_view needle = list.filter.search;
    const std::vector<IssueRow>& rows = *list.rows;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const IssueRow& row = rows[i];
        ++list.counts[severity_index(row.severity)];
        list.safe_fixes += row.fix && ui::fix_is_safe(row.fix->fix) && !ui::is_navigation_fix(row.fix->fix) && row.severity != Severity::Info;
        if (list.filter.show[severity_index(row.severity)] && matches(row, needle)) {
            list.shown.push_back(static_cast<u32>(i));
            ++list.shown_counts[severity_index(row.severity)];
        }
    }
    list.laid_out_w = -1.f;
}

void draw_issue_list(Shell& s, IssueList& list) {
    if (!ImGui::BeginChild("##issue_list", ImVec2(0.f, 0.f), ImGuiChildFlags_None)) {
        ImGui::EndChild();
        return;
    }
    const std::vector<IssueRow>& rows = *list.rows;
    const float text_w = std::max(px(80.f), ImGui::GetContentRegionAvail().x - icon_column());
    const float learned_h = g_button_h;
    // Rows are grouped by severity (issue_rows sorts them), so a group starts where the severity changes.
    const auto starts_group = [&](std::size_t k) {
        return k == 0 || rows[list.shown[k]].severity != rows[list.shown[k - 1]].severity;
    };
    if (list.laid_out_w != text_w || list.tops.size() != list.shown.size() + 1) {
        list.laid_out_w = text_w;
        list.tops.clear();
        float y = 0.f;
        for (std::size_t k = 0; k < list.shown.size(); ++k) {
            list.tops.push_back(y);
            if (starts_group(k)) y += header_h();
            y += row_height(rows[list.shown[k]], text_w);
        }
        list.tops.push_back(y);
    }
    const float scroll = ImGui::GetScrollY();
    const float view_h = ImGui::GetWindowHeight();
    const bool  draw_all = publish_mutant() == "draw-all";
    const auto  after = std::upper_bound(list.tops.begin(), list.tops.end() - 1, scroll);
    std::size_t k = draw_all || after == list.tops.begin() ? 0 : static_cast<std::size_t>(after - list.tops.begin()) - 1;
    const float x0 = ImGui::GetCursorPosX();
    const float y0 = ImGui::GetCursorPosY();
    std::size_t drawn = 0;
    for (; k < list.shown.size() && (draw_all || list.tops[k] < scroll + view_h); ++k) {
        const IssueRow& row = rows[list.shown[k]];
        float row_top = y0 + list.tops[k];
        if (starts_group(k)) {
            ImGui::SetCursorPos(ImVec2(x0, row_top));
            draw_group_header(row.severity, list.shown_counts[severity_index(row.severity)]);
            row_top += header_h();
        }
        ImGui::SetCursorPos(ImVec2(x0, row_top));
        ImGui::PushID(static_cast<int>(list.shown[k]));
        const bool fixed = draw_row(s, row, text_w);
        ImGui::PopID();
        ++drawn;
        const ImVec2 min = ImGui::GetWindowPos();
        const float  bottom = min.y + y0 + list.tops[k + 1] - scroll;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(min.x, bottom), ImVec2(min.x + ImGui::GetWindowWidth(), bottom), tok::border);
        if (fixed) break;
    }
    ImGui::SetCursorPos(ImVec2(x0, y0 + list.tops.back()));
    ImGui::Dummy(ImVec2(1.f, 0.f));
    ImGui::EndChild();
    if (g_button_h != learned_h) list.laid_out_w = -1.f;   // the first drawn button corrects the guessed height
    if (g_probe_on) {
        ++g_probe.frames;
        g_probe.rows_drawn += drawn;
        g_probe.max_rows_in_frame = std::max(g_probe.max_rows_in_frame, drawn);
        g_probe.rows_total = list.shown.size();
    }
}

namespace issue_list_probe {
void count(bool on) {
    g_probe_on = on;
    if (on) g_probe = {};
}
IssueListProbe counters() { return g_probe; }
}  // namespace issue_list_probe

}  // namespace echo::shell
