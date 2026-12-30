#pragma once
// How every row of the Scene list looks and is pressed: scene_part.cpp draws the map's objects with these, and
// hierarchy_panel.cpp and volumetric_light_ui.cpp the closed groups under them.
#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <imgui_internal.h>
#include <lucide_icons.h>

#include <ui/scene_rows.hpp>

#include "kit_imgui.hpp"
#include "ui_kit.hpp"

namespace echo::shell::scene_row {

inline float text_y(float top, float height) { return top + (height - ImGui::GetTextLineHeight()) * 0.5f; }

// The " 12" at the end of "Screen button 12"; empty for a name without a number.
inline std::string_view name_number(std::string_view name) {
    const std::size_t last = name.find_last_not_of("0123456789");
    return last == std::string_view::npos || last + 1 == name.size() || name[last] != ' ' ? std::string_view() : name.substr(last);
}

// Dimmed when hidden, with a line through it. A name too long for its row keeps its number, which tells alike rows apart.
inline void draw_name(ImVec2 at, float right, const char* name, ImU32 colour, bool struck) {
    const ImVec2 size = ImGui::CalcTextSize(name);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    const std::string_view number = at.x + size.x > right ? name_number(name) : std::string_view();
    const char*            words_end = number.empty() ? nullptr : number.data();
    const float            words_right = number.empty() ? right : right - ImGui::CalcTextSize(number.data()).x;
    const ImVec2           words = ImGui::CalcTextSize(name, words_end);
    ImGui::RenderTextEllipsis(draw, at, ImVec2(words_right, at.y + size.y), words_right, words_right, name, words_end, &words);
    if (!number.empty()) draw->AddText(ImVec2(words_right, at.y), colour, number.data());
    ImGui::PopStyleColor();
    if (struck) {
        const float y = std::floor(at.y + size.y * 0.55f);
        draw->AddLine(ImVec2(at.x, y), ImVec2(std::min(right, at.x + size.x), y), colour, px(1));
    }
}

struct RowBox {
    ImVec2 min, max;
    bool   pressed{};
    bool   hovered{};
};

// The row's own click area. A press on a selected row waits for the release, so a drag takes the whole selection.
inline RowBox row_box(bool selected, float height) {
    RowBox box;
    const bool released = kit::Selectable(kit::label("##row"), selected, ImGuiSelectableFlags_AllowOverlap, ImVec2(0, height));
    box.min = ImGui::GetItemRectMin();
    box.max = ImGui::GetItemRectMax();
    box.pressed = released && !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
    box.hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseHoveringRect(box.min, box.max);
    return box;
}

// An icon button in the row, `from_right` buttons from its right end.
inline bool draw_mark(const RowBox& box, int from_right, const char* id, const char* icon, const char* tip, bool on) {
    ImGui::SetCursorScreenPos(ImVec2(box.max.x - px(4) - ImGui::GetFrameHeight() * static_cast<float>(from_right + 1), box.min.y));
    return kit::IconButton(ui::shown_text(id), ui::shown_text(icon), ui::shown_text(tip), on);
}

// The count at the right end, before the marks a row shows. Returns where the name must stop.
inline float draw_count(const RowBox& box, float y, float marks_width, std::size_t count) {
    const std::string text = std::to_string(count);
    const float       x = box.max.x - px(8) - marks_width - ImGui::CalcTextSize(text.c_str()).x;
    kit::AddText(ImGui::GetWindowDrawList(), ImVec2(x, y), tok::text_dim, kit::text(text.c_str()));
    return x - px(6);
}

inline void draw_arrow(const RowBox& box, float y, bool open, float indent = 6.f) {
    kit::AddText(ImGui::GetWindowDrawList(), ImVec2(box.min.x + px(indent), y), tok::text_dim, open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT);
}

// Whether a group is open: closed again in every map that is opened.
struct Fold {
    bool open{};
    u64  generation{};
    bool& in(u64 document_generation) {
        if (document_generation != generation) open = false;
        generation = document_generation;
        return open;
    }
};

// A heading as Props and Lights have one: its arrow, its name and its count. A click anywhere opens or closes it.
inline RowBox draw_heading(const char* name, std::size_t count, bool& open, float height) {
    const RowBox box = row_box(false, height);
    if (box.pressed) open = !open;
    const float y = text_y(box.min.y, height);
    draw_arrow(box, y, open);
    draw_name(ImVec2(box.min.x + px(26), y), draw_count(box, y, 0.f, count), name, tok::text, false);
    return box;
}

// The icon and the name of a row under a heading.
inline void draw_entry(const RowBox& box, float height, float indent, const char* icon, const char* name, bool dim, bool struck, float marks_width = 0.f) {
    const float y = text_y(box.min.y, height);
    const float left = box.min.x + px(indent);
    kit::AddText(ImGui::GetWindowDrawList(), ImVec2(left, y), struck ? tok::text_disabled : tok::text_dim, kit::text(icon));
    draw_name(ImVec2(left + px(22), y), box.max.x - px(4) - marks_width, kit::text(name).c_str(), struck ? tok::text_disabled : dim ? tok::text_dim : tok::text, struck);
}

struct GroupRow {
    u64         key{};
    std::string name;
    const char* icon{};
    bool        selected{};
};

struct Group {
    Fold               fold;
    std::optional<u64> revealed;
};

// A closed group under the objects: nothing when no row fits `search`. A selection made elsewhere opens it and shows its
// row. `shown` turns true when it is drawn. Returns the key of the row that was clicked.
inline std::optional<u64> draw_group(Group& group, const char* title, std::span<const GroupRow> rows, std::string_view search, u64 document_generation, float height, bool& shown) {
    const auto        fits = [&](const GroupRow& row) { return search.empty() || ui::text_has_words(row.name, search); };
    const std::size_t count = static_cast<std::size_t>(std::ranges::count_if(rows, fits));
    if (count == 0) return std::nullopt;
    shown = true;
    const auto               selected = std::ranges::find(rows, true, &GroupRow::selected);
    const std::optional<u64> key = selected != rows.end() ? std::optional(selected->key) : std::nullopt;
    const bool               reveal = key && key != group.revealed;
    std::optional<u64>       pressed;
    bool&                    open = group.fold.in(document_generation);
    group.revealed = key;
    open = open || reveal;
    ImGui::PushID(title);
    (void)draw_heading(title, count, open, height);
    if (open || !search.empty()) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const GroupRow& row = rows[i];
            if (!fits(row)) continue;
            ImGui::PushID(static_cast<int>(i));
            const RowBox box = row_box(row.selected, height);
            if (reveal && row.selected) ImGui::SetScrollHereY();
            if (box.pressed) pressed = row.key;
            draw_entry(box, height, 26.f, row.icon, row.name.c_str(), false, false);
            ImGui::PopID();
        }
    }
    ImGui::PopID();
    return pressed;
}

}  // namespace echo::shell::scene_row
