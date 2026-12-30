#include <algorithm>
#include <array>
#include <string>

#include <echo/foundation/error_text.hpp>

#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct Source {
    std::string_view name;
    ImU32            colour;
    bool             shown{true};
};

// "guard" is the Play network guard; it is always shown, since it says why a game was stopped.
std::array<Source, 3> g_sources{Source{"editor", tok::accent}, Source{"loader", tok::info}, Source{"game", tok::text_dim}};

struct LogView {
    ui::FilteredLogIndex visible;
    bool                 follow{true};
    bool                 infos{true};
    bool                 warnings{true};
    bool                 errors{true};
    std::array<char, 96> find{};
    std::string          words;           // `find` in small letters, as filtered last
    unsigned             words_edits{};
};
LogView g_view;

std::string lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
}

// What the list was filtered by: a new value makes it filter again.
unsigned filter_key() {
    unsigned key = 0;
    for (std::size_t i = 0; i < g_sources.size(); ++i) key |= g_sources[i].shown ? 1u << i : 0u;
    key |= (g_view.infos ? 8u : 0u) | (g_view.warnings ? 16u : 0u) | (g_view.errors ? 32u : 0u);
    return key | g_view.words_edits << 6;
}

bool level_shown(LogLevel level) {
    switch (level) {
    case LogLevel::Warning: return g_view.warnings;
    case LogLevel::Error: return g_view.errors;
    default: return g_view.infos;
    }
}

bool passes(const LogLine& line) {
    if (!level_shown(line.level)) return false;
    const auto source = std::ranges::find(g_sources, line.source, &Source::name);
    if (source != g_sources.end() && !source->shown) return false;
    return g_view.words.empty() || lower(foundation::worded_error_codes(line.text)).find(g_view.words) != std::string::npos;
}

ImU32 source_colour(std::string_view name) {
    for (const Source& source : g_sources) {
        if (name == source.name) return source.colour;
    }
    return tok::error;
}

ImU32 level_colour(LogLevel level) {
    switch (level) {
    case LogLevel::Info: return tok::text;
    case LogLevel::Success: return tok::ok;
    case LogLevel::Warning: return tok::warn;
    case LogLevel::Error: return tok::error;
    }
    return tok::text;
}

std::string as_text(const LogLine& line) {
    return std::string("[").append(line.source).append("] ").append(foundation::worded_error_codes(line.text));
}

// On the same line when it still fits.
void next_control(float width) {
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < width) ImGui::NewLine();
}

void draw_filters(Shell& s) {
    ImGui::SetNextItemWidth(std::min(px(220), ImGui::GetContentRegionAvail().x));
    kit::SearchField("##find", g_view.find.data(), g_view.find.size(), "Find in the log");
    if (std::string words = lower(g_view.find.data()); words != g_view.words) {
        g_view.words = std::move(words);
        ++g_view.words_edits;
    }
    const auto tick = [](const char* label, bool* on, ImU32 colour, const std::string& tip) {
        next_control(ImGui::CalcTextSize(label).x + ImGui::GetFrameHeight() + px(8));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, colour);
        kit::Checkbox(kit::gated_label(label), on);
        ImGui::PopStyleColor();
        if (!tip.empty()) item_tooltip(tip);
    };
    tick("Info", &g_view.infos, tok::text, "");
    tick("Warnings", &g_view.warnings, tok::warn, "");
    tick("Errors", &g_view.errors, tok::error, "");
    for (Source& source : g_sources) tick(std::string(source.name).c_str(), &source.shown, source.colour, std::string("console.source_").append(source.name));
    tick("Follow", &g_view.follow, tok::accent, "console.follow");
    next_control(px(80));
    if (kit::Button(ICON_LC_COPY "  Copy", kit::Kind::Secondary, kit::Size::Sm)) {
        std::string text;
        for (const std::uint64_t number : g_view.visible.numbers()) text.append(as_text(s.log.at_number(number))).append("\n");
        ImGui::SetClipboardText(text.c_str());
    }
    item_tooltip("console.copy");
    next_control(px(80));
    if (kit::Button(ICON_LC_TRASH_2 "  Clear", kit::Kind::Secondary, kit::Size::Sm)) s.log.clear();
    item_tooltip("console.clear");
}

void draw_line(const LogLine& line, int row, float tag_width) {
    const float x = ImGui::GetCursorPosX();
    ImGui::PushID(row);
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, source_colour(line.source));
    kit::Text(kit::format("[%.*s]", static_cast<int>(line.source.size()), line.source.data()));
    ImGui::PopStyleColor();
    ImGui::SameLine(x + tag_width);
    ImGui::PushStyleColor(ImGuiCol_Text, level_colour(line.level));
    const std::string worded = foundation::worded_error_codes(line.text);
    kit::TextUnformatted(kit::text(worded.c_str()));
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    if (ImGui::BeginPopupContextItem("##line")) {
        if (kit::Selectable(kit::label("Copy this line"))) ImGui::SetClipboardText(as_text(line).c_str());
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

void draw_console(Shell& s) {
    draw_filters(s);
    if (s.log.empty()) return empty_hint(ICON_LC_TERMINAL, ui_text("console.empty"));
    g_view.visible.refresh(s.log, filter_key(), passes);
    const std::vector<std::uint64_t>& visible = g_view.visible.numbers();
    if (visible.empty()) return kit::TextDisabled("No line matches. Change the search or the ticks above.");

    ImGui::BeginChild("##console_lines", ImVec2(0.f, 0.f), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    kit::PushFont(kit::Font::Mono);
    const float      tag_width = ImGui::CalcTextSize("[loader] ").x;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(visible.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) draw_line(s.log.at_number(visible[static_cast<std::size_t>(row)]), row, tag_width);
    }
    if (g_view.follow && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetTextLineHeight()) ImGui::SetScrollHereY(1.f);
    kit::PopFont();
    ImGui::EndChild();
}

const PanelRegistration kConsolePanel{{
    .id = "Console",
    .title = "Log",
    .icon = ICON_LC_TERMINAL,
    .slot = DockSlot::Bottom,
    .order = 1,
    .body = draw_console,
}};

}  // namespace

void draw_log_page(Shell& s) { draw_console(s); }
}  // namespace echo::shell
