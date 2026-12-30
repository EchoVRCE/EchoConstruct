#include "guide_panel.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <utility>

#include <echo/foundation/primitives.hpp>
#include <ui/help_pages.hpp>
#include <ui/share_info.hpp>

#include "agent/agent_docs.hpp"
#include "commands.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "viewport_tools.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

GuideMutant g_guide_mutant = GuideMutant::None;

namespace {

namespace fs = std::filesystem;

bool is_digit(char c) { return c >= '0' && c <= '9'; }

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// "3. Make a map" -> "Make a map"
std::string_view section_title(std::string_view heading) {
    std::size_t digits = 0;
    while (digits < heading.size() && is_digit(heading[digits])) ++digits;
    if (digits > 0 && heading.substr(digits).starts_with(". ")) return heading.substr(digits + 2);
    return heading;
}

bool same_title(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}

const agent::DocPage* creator_page(std::string_view name) {
    for (const agent::DocPage& page : agent::guide_pages()) {
        if (page.name == name) return &page;
    }
    return nullptr;
}

bool leads_to_a_page(std::string_view target) {
    if (target.starts_with('#')) return true;
    const std::optional<std::string> page = ui::help_page_from_link(target);
    if (!page) return false;
    const std::string_view name = std::string_view(*page).substr(0, page->find('#'));
    return name.empty() || creator_page(name) != nullptr;
}

// Back-ticked spans are mono and `**` spans bold; a link "[text](target)" to no help page keeps only its text.
std::vector<GuideWord> inline_words(std::string_view text) {
    std::vector<GuideWord> words;
    std::string            word, link;
    bool                   mono = false, bold = false, space_before = false;
    std::size_t            skip_from = std::string_view::npos, skip_to = 0;
    const auto flush = [&] {
        if (word.empty()) return;
        words.push_back({std::move(word), mono ? GuideStyle::Mono : bold ? GuideStyle::Bold : GuideStyle::Plain, space_before, link});
        word.clear();
        space_before = false;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == skip_from) {
            if (!link.empty()) flush();
            link.clear();
            i = skip_to;
            skip_from = std::string_view::npos;
            continue;
        }
        const char c = text[i];
        if (c == '`') {
            flush();
            mono = !mono;
        } else if (mono) {
            if (c == ' ') {
                flush();
                space_before = true;
            } else {
                word += c;
            }
        } else if (c == '*' && i + 1 < text.size() && text[i + 1] == '*') {
            flush();
            bold = !bold;
            ++i;
        } else if (const std::size_t close = c == '[' ? text.find("](", i) : std::string_view::npos;
                   close != std::string_view::npos && text.find(')', close) != std::string_view::npos) {
            skip_from = close;
            skip_to = text.find(')', close);
            if (const std::string_view target = text.substr(close + 2, skip_to - close - 2); leads_to_a_page(target)) {
                flush();
                link = target;
            }
        } else if (c == ' ') {
            flush();
            space_before = true;
        } else {
            word += c;
        }
    }
    flush();
    return words;
}

// "- item" -> "-"; "12. item" -> "12."; anything else -> "".
std::string_view list_marker(std::string_view line) {
    if (line.starts_with("- ")) return line.substr(0, 1);
    std::size_t digits = 0;
    while (digits < line.size() && is_digit(line[digits])) ++digits;
    if (digits > 0 && line.substr(digits).starts_with(". ")) return line.substr(0, digits + 1);
    return {};
}

// "| a | `b|c` |" -> the words of a and of `b|c`.
std::vector<std::vector<GuideWord>> table_row(std::string_view line) {
    line.remove_prefix(1);
    while (line.ends_with(' ')) line.remove_suffix(1);
    if (line.ends_with('|')) line.remove_suffix(1);
    std::vector<std::vector<GuideWord>> cells;
    std::string                         cell;
    bool                                mono = false;
    const auto finish = [&] {
        cells.push_back(inline_words(cell));
        cell.clear();
    };
    for (const char c : line) {
        if (c == '`') mono = !mono;
        if (c == '|' && !mono) finish();
        else cell += c;
    }
    finish();
    return cells;
}

// The "|---|:--:|" line under a header.
bool is_table_rule(std::string_view line) { return line.find('-') != std::string_view::npos && line.find_first_not_of("|-: ") == std::string_view::npos; }

struct GuideState {
    fs::path                   path;
    fs::file_time_type         mtime{};
    bool                       read{};
    double                     checked_at{-1.0};
    GuideDoc                   doc;
    std::optional<std::size_t> scroll_to;   // into doc.sections
    std::string                error;
    std::string                page;              // a docs/creator page opened by an anchor; empty: the user guide
    std::optional<std::size_t> scroll_to_block;   // into doc.blocks: an anchor's heading
    std::string                clicked;           // a link's target, followed next frame: it replaces the page being drawn
    std::array<char, 96>       query{};
    std::vector<const GuideHeading*> hits;        // the search's, refreshed when the query changes
} g_guide;

std::vector<GuideHeading> g_heading_index;
std::vector<ui::HelpSection> g_help_sections;   // beside g_heading_index: what each heading's search reads
bool                      g_heading_index_built = false;

std::string joined(const std::vector<GuideWord>& words) {
    std::string text;
    for (const GuideWord& word : words) {
        if (word.space_before) text += ' ';
        text += word.text;
    }
    return text;
}

void refresh_guide() {
    if (!g_guide.page.empty()) {   // embedded in the binary, so read once per opening
        if (g_guide.read) return;
        const agent::DocPage* page = creator_page(g_guide.page);
        g_guide.doc = page != nullptr ? parse_guide(page->text, g_guide_mutant) : GuideDoc{};
        g_guide.read = true;
        g_guide.error.clear();
        return;
    }
    const fs::path  path = ui::user_guide_path(shipped_data_dir());
    std::error_code ec;
    const fs::file_time_type mtime = fs::last_write_time(path, ec);
    if (ec) {
        g_guide = GuideState{.path = path, .checked_at = g_guide.checked_at, .error = ui_text("guide.missing")};
        return;
    }
    if (g_guide.read && path == g_guide.path && mtime == g_guide.mtime) return;
    std::ifstream in(path, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (!in.good() && !in.eof()) {
        g_guide = GuideState{.path = path, .checked_at = g_guide.checked_at, .error = ui_text("guide.unreadable")};
        return;
    }
    g_guide.path = path;
    g_guide.mtime = mtime;
    g_guide.read = true;
    g_guide.doc = parse_guide(text, g_guide_mutant);
    g_guide.scroll_to.reset();
    g_guide.error.clear();
}

kit::Font font_for(GuideStyle style) {
    switch (style) {
    case GuideStyle::Plain: return kit::Font::Ui;
    case GuideStyle::Bold: return kit::Font::Title;
    case GuideStyle::Mono: return kit::Font::Mono;
    }
    return kit::Font::Ui;
}

// Search over every docs/creator page, one hit for each heading: once per changed query, never per frame.
void draw_guide_search() {
    ImGui::SetNextItemWidth(-1.f);
    if (kit::InputTextWithHint(kit::label("##guide_search"), kit::opt_text(ui_text("guide.search")), g_guide.query.data(), g_guide.query.size()))
        guide_search(g_guide.query.data(), g_guide.hits);
    if (g_guide.query[0] == '\0') return;
    if (g_guide.hits.empty()) kit::TextDisabled(kit::format("%s", ui_text("guide.search.none")));
    for (const GuideHeading* hit : g_guide.hits) {
        ImGui::PushID(hit);
        if (kit::Selectable(kit::label(hit->heading.c_str()))) {
            open_guide_anchor(hit->page + "#" + hit->slug);
            g_guide.query[0] = '\0';
            g_guide.hits.clear();
        }
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%s", hit->page.c_str()));
        ImGui::PopID();
    }
    ImGui::Separator();
}

// Lays words out left to right and wraps at the content edge; a line breaks only where the source had a space.
void draw_words(const std::vector<GuideWord>& words) {
    const float right = ImGui::GetContentRegionAvail().x;
    float       x = 0.f;
    bool        line_start = true;
    for (const GuideWord& w : words) {
        kit::PushFont(font_for(w.style));
        const char* begin = w.text.data();
        const char* end = begin + w.text.size();
        const float width = ImGui::CalcTextSize(begin, end).x;
        const float gap = w.space_before ? ImGui::CalcTextSize(" ").x : 0.f;
        if (!line_start && w.space_before && x + gap + width > right) line_start = true;
        if (line_start) {
            x = width;
        } else {
            ImGui::SameLine(0.f, gap);
            x += gap + width;
        }
        const bool coloured = w.style == GuideStyle::Mono || !w.link.empty();
        if (coloured) ImGui::PushStyleColor(ImGuiCol_Text, tok::accent);
        kit::TextUnformatted(kit::text(begin, end));
        if (coloured) ImGui::PopStyleColor();
        if (!w.link.empty()) {
            const ImVec2 low = ImGui::GetItemRectMin(), high = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(low.x, high.y), high, tok::accent);
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (ImGui::IsItemClicked()) g_guide.clicked = w.link;
        }
        kit::PopFont();
        line_start = false;
    }
}

std::size_t letters(const std::vector<GuideWord>& words) {
    std::size_t count = 0;
    for (const GuideWord& w : words) count += w.text.size() + 1;
    return count;
}

void draw_table(const GuideBlock& block) {
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings;
    ImGui::PushID(&block);
    if (ImGui::BeginTable("##table", static_cast<int>(block.columns), kFlags)) {
        for (std::size_t c = 0; c < block.columns; ++c) {
            std::size_t longest = 0;
            for (std::size_t i = c; i < block.cells.size(); i += block.columns) longest = std::max(longest, letters(block.cells[i]));
            // A column of long sentences leaves a column of short names room.
            ImGui::TableSetupColumn(nullptr, ImGuiTableColumnFlags_WidthStretch, static_cast<float>(std::clamp<std::size_t>(longest, 12, 48)));
        }
        for (std::size_t i = 0; i < block.cells.size(); ++i) {
            if (i % block.columns == 0) ImGui::TableNextRow(i == 0 ? ImGuiTableRowFlags_Headers : ImGuiTableRowFlags_None);
            ImGui::TableNextColumn();
            draw_words(block.cells[i]);
        }
        ImGui::EndTable();
    }
    ImGui::PopID();
    ImGui::Spacing();
}

void draw_block(const GuideBlock& block, const GuideBlock* next) {
    switch (block.kind) {
    case GuideBlockKind::Title:
    case GuideBlockKind::Section:
    case GuideBlockKind::Subsection:
        if (block.kind != GuideBlockKind::Title) ImGui::Spacing();
        kit::PushFont(kit::Font::Title);
        kit::TextUnformatted(kit::text(block.heading.c_str()));
        kit::PopFont();
        if (block.kind != GuideBlockKind::Subsection) ImGui::Separator();
        ImGui::Spacing();
        return;
    case GuideBlockKind::Paragraph:
        draw_words(block.words);
        ImGui::Spacing();
        return;
    case GuideBlockKind::ListItem: {
        const float depth = px(18) * static_cast<float>(block.depth);
        const float marker_column = px(22);
        if (depth > 0.f) ImGui::Indent(depth);
        const float start_x = ImGui::GetCursorPosX();
        if (block.marker == "-") ImGui::Bullet();
        else kit::TextUnformatted(kit::text(block.marker.c_str()));
        ImGui::SameLine(start_x + marker_column);
        ImGui::Indent(marker_column);   // also puts the cursor at the text column, on the marker's line
        draw_words(block.words);
        ImGui::Unindent(marker_column + depth);
        if (next == nullptr || next->kind != GuideBlockKind::ListItem) ImGui::Spacing();
        return;
    }
    case GuideBlockKind::Table:
        draw_table(block);
        return;
    }
}

bool scroll_to_slug(std::string_view slug) {
    for (std::size_t i = 0; i < g_guide.doc.blocks.size(); ++i) {
        const GuideBlock& block = g_guide.doc.blocks[i];
        if (block.heading.empty() || heading_slug(block.heading) != slug) continue;
        g_guide.scroll_to_block = i;
        return true;
    }
    return false;
}

void follow_link(const std::string& target) {
    const std::string page = target.starts_with('#') ? std::string() : ui::help_page_from_link(target).value_or(std::string());
    if (!page.empty() && page.front() != '#') {
        open_guide_anchor(page);
        return;
    }
    if (!target.starts_with('#')) show_user_guide();   // its own page has no name
    const std::size_t hash = target.find('#');
    if (hash != std::string::npos) scroll_to_slug(std::string_view(target).substr(hash + 1));
}

void draw_guide(Shell&) {
    if (!g_guide.clicked.empty()) follow_link(std::exchange(g_guide.clicked, {}));
    // The mtime is checked once a second, not every frame; the parse happens only when it changed.
    if (const double now = ImGui::GetTime(); now - g_guide.checked_at >= 1.0) {
        g_guide.checked_at = now;
        refresh_guide();
    }
    if (!g_guide.error.empty()) {
        kit::TextWrapped(kit::format("%s", g_guide.error.c_str()));
        kit::PushFont(kit::Font::Mono);
        kit::TextWrapped(kit::format("%s", echo::path_utf8(g_guide.path).c_str()));
        kit::PopFont();
        return;
    }
    draw_guide_search();
    if (!g_guide.page.empty()) {
        if (kit::Button("Back to the user guide")) show_user_guide();
        item_tooltip("guide.back");
    }
    const GuideDoc& doc = g_guide.doc;
    if (!doc.sections.empty()) {
        ImGui::SetNextItemWidth(-1.f);
        if (kit::BeginCombo(kit::label("##guide_jump"), kit::opt_text(ui_text("guide.jump")))) {
            for (std::size_t k = 0; k < doc.sections.size(); ++k) {
                if (kit::Selectable(kit::label(doc.blocks[doc.sections[k]].heading.c_str()))) g_guide.scroll_to = k;
            }
            ImGui::EndCombo();
        }
        item_tooltip("guide.jump.tip");
    }
    if (ImGui::BeginChild("##guide_text")) {
        ImGui::PushTextWrapPos(0.f);
        if (doc.blocks.empty()) kit::EmptyState(ICON_LC_BOOK_OPEN, "This page is empty", nullptr);
        for (std::size_t i = 0; i < doc.blocks.size(); ++i) {
            if ((g_guide.scroll_to && doc.sections[*g_guide.scroll_to] == i) || g_guide.scroll_to_block == i) {
                ImGui::SetScrollHereY(0.f);
                g_guide.scroll_to.reset();
                g_guide.scroll_to_block.reset();
            }
            draw_block(doc.blocks[i], i + 1 < doc.blocks.size() ? &doc.blocks[i + 1] : nullptr);
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
}

const PanelRegistration kGuidePanel{{
    .id = "Guide",
    .title = "Guide",
    .icon = ICON_LC_BOOK_OPEN,
    .slot = DockSlot::Right,
    .order = 9,
    .body = draw_guide,
    .starts_closed = true,
}};

}  // namespace

void draw_guide_page(Shell& s) { draw_guide(s); }

GuideDoc parse_guide(std::string_view markdown, GuideMutant mutant) {
    GuideDoc    doc;
    std::string pending;
    GuideBlock  open;
    bool        has_open = false, in_table = false;
    const auto finish = [&] {
        in_table = false;
        if (!has_open) return;
        open.words = inline_words(pending);
        doc.blocks.push_back(std::move(open));
        open = {};
        pending.clear();
        has_open = false;
    };
    const auto heading = [&](GuideBlockKind kind, std::string_view text) {
        finish();
        if (kind == GuideBlockKind::Section) doc.sections.push_back(doc.blocks.size());
        doc.blocks.push_back({.kind = kind, .heading = std::string(text)});
    };
    std::size_t at = 0;
    while (at <= markdown.size()) {
        std::size_t eol = markdown.find('\n', at);
        if (eol == std::string_view::npos) eol = markdown.size();
        std::string_view line = markdown.substr(at, eol - at);
        at = eol + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        const std::size_t indent = std::min(line.find_first_not_of(' '), line.size());
        const std::string_view text = line.substr(indent);
        if (text.empty() || text.starts_with("<!--")) {   // a one-line comment, for whoever writes the page
            finish();
        } else if (indent == 0 && text.starts_with("# ")) {
            heading(GuideBlockKind::Title, text.substr(2));
        } else if (indent == 0 && text.starts_with("## ") && mutant != GuideMutant::NoHeadings) {
            heading(GuideBlockKind::Section, text.substr(3));
        } else if (indent == 0 && text.starts_with("### ")) {
            heading(GuideBlockKind::Subsection, text.substr(4));
        } else if (text.starts_with('|')) {
            if (!in_table) {
                finish();
                doc.blocks.push_back({.kind = GuideBlockKind::Table});
                in_table = true;
            } else if (is_table_rule(text)) {
                continue;
            }
            GuideBlock&                         table = doc.blocks.back();
            std::vector<std::vector<GuideWord>> row = table_row(text);
            if (table.columns == 0) table.columns = row.size();
            row.resize(table.columns);
            std::ranges::move(row, std::back_inserter(table.cells));
        } else if (const std::string_view marker = list_marker(text); !marker.empty()) {
            finish();
            open = {.kind = GuideBlockKind::ListItem, .marker = std::string(marker), .depth = indent > 0 ? 1 : 0};
            pending = text.substr(marker.size() + 1);
            has_open = true;
        } else if (has_open) {
            pending += ' ';
            pending += text;
        } else {
            open = {.kind = GuideBlockKind::Paragraph};
            pending = text;
            has_open = true;
        }
    }
    finish();
    return doc;
}

const GuideDoc& guide_document() {
    refresh_guide();
    return g_guide.doc;
}

bool show_guide_section(std::string_view heading) {
    if (!g_guide.page.empty()) show_user_guide();
    const GuideDoc& doc = guide_document();
    show_panel("Guide");
    const std::string_view wanted = section_title(heading);
    for (std::size_t k = 0; k < doc.sections.size(); ++k) {
        if (!same_title(section_title(doc.blocks[doc.sections[k]].heading), wanted)) continue;
        g_guide.scroll_to = k;
        return true;
    }
    const std::optional<std::string> moved = ui::help_page_for(wanted);
    if (!moved) return false;
    return moved->starts_with('#') ? scroll_to_slug(std::string_view(*moved).substr(1)) : open_guide_anchor(*moved);
}

std::string heading_slug(std::string_view heading) {
    std::string slug;
    for (const char c : heading) {
        const char l = lower(c);
        if ((l >= 'a' && l <= 'z') || is_digit(l) || l == '-' || l == '_') slug += l;
        else if (l == ' ') slug += '-';
    }
    return slug;
}

std::span<const GuideHeading> guide_heading_index() {
    if (!g_heading_index_built) {
        g_heading_index_built = true;
        if (!menus6_mutant("guide-unindexed")) {
            for (const agent::DocPage& page : agent::guide_pages()) {
                for (const GuideBlock& block : parse_guide(page.text).blocks) {
                    if (!block.heading.empty()) {
                        g_heading_index.push_back({page.name, block.heading, heading_slug(block.heading)});
                        g_help_sections.push_back({ui::help_words(block.heading), {}});
                    }
                    if (g_help_sections.empty()) continue;
                    std::string text = joined(block.words);
                    for (const std::vector<GuideWord>& cell : block.cells) text += ' ' + joined(cell);
                    g_help_sections.back().text += ui::help_words(text);
                }
            }
        }
    }
    return g_heading_index;
}

void guide_search(std::string_view query, std::vector<const GuideHeading*>& hits) {
    constexpr std::size_t kMostHits = 12;
    const std::span<const GuideHeading> headings = guide_heading_index();
    hits.clear();
    for (const std::size_t place : ui::search_help(g_help_sections, query)) {
        if (hits.size() == kMostHits) break;
        hits.push_back(&headings[place]);
    }
}

bool open_guide_anchor(std::string_view anchor) {
    const std::size_t hash = anchor.find('#');
    const std::string_view page = anchor.substr(0, hash);
    const std::string_view slug = hash == std::string_view::npos ? std::string_view{} : anchor.substr(hash + 1);
    show_panel("Guide");
    if (menus6_mutant("anchor-off") || creator_page(page) == nullptr) return false;
    g_guide.page = page;
    g_guide.read = false;
    refresh_guide();
    g_guide.scroll_to.reset();
    g_guide.scroll_to_block.reset();
    return slug.empty() || scroll_to_slug(slug);
}

void show_user_guide() {
    g_guide.page.clear();
    g_guide.read = false;
    g_guide.scroll_to_block.reset();
    refresh_guide();
}

}  // namespace echo::shell
