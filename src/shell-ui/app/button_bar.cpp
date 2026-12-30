// The button bar, its dropdowns, and the search rows they give. One level deep: a dropdown row cannot open another.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <cfloat>
#include <cstring>

#include <imgui_internal.h>
#include <lucide_icons.h>

#include "page_work.hpp"
#include "panels.hpp"
#include "search_box.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"

namespace echo::shell {
namespace {

constexpr float kButtonHeight = 52;
constexpr float kButtonLeastWidth = 58;
constexpr float kButtonPad = 8;
constexpr float kIconSize = 20;
constexpr float kDividerWidth = 17;
constexpr float kMenuLeastWidth = 214;
constexpr float kMenuRowHeight = 26;
constexpr const char* kMore = "More";
// Finish lighting and its gear take two of the Map bar's places.
constexpr std::size_t most_buttons(Bar bar) { return bar == Bar::Map ? kMaxBarControls - 2 : kMaxBarControls; }

struct BarSet {
    std::vector<BarButton> buttons;
    bool                   sorted{};
};
BarSet& bar_set(Bar bar) {
    static std::array<BarSet, kBarCount> sets;
    return sets[static_cast<std::size_t>(bar)];
}

std::span<const BarButton> bar_buttons(Bar bar) {
    BarSet& set = bar_set(bar);
    if (!set.sorted) {
        std::ranges::stable_sort(set.buttons, {}, [](const BarButton& b) { return std::pair(b.group, b.order); });
        set.sorted = true;
    }
    return set.buttons;
}

std::vector<void (*)(Shell&, std::vector<SearchRow>&)>& search_sources() {
    static std::vector<void (*)(Shell&, std::vector<SearchRow>&)> sources;
    return sources;
}

// The dropdowns outside the bar, noted as they are drawn so that search finds their rows too.
struct SideMenu {
    std::string_view id;
    const char*      label{};
    void             (*entries)(Shell&, std::vector<MenuEntry>&){};
};
std::vector<SideMenu> g_side_menus;

std::string g_dropdown_to_open;
bool asked_to_open(std::string_view id) {
    if (g_dropdown_to_open != id) return false;
    g_dropdown_to_open.clear();
    return true;
}

std::vector<MenuEntry> g_rows;          // the open dropdown's; only one is open at a time
bool                   g_rows_stale{};   // a click may have changed what they say

bool is_more(const BarButton& button) { return std::strcmp(button.label, kMore) == 0; }

bool given(const char* text) { return text != nullptr && text[0] != '\0'; }

const char* why_not(const Shell& s, const char* (*unavailable)(const Shell&)) {
    const char* why = unavailable != nullptr ? unavailable(s) : nullptr;
    return given(why) ? why : nullptr;
}

ImU32 faded(ImU32 colour) { return ImGui::GetColorU32(colour, 0.42f); }

// Text in the kit's gate, drawn at `size` with its middle at `middle_y`; returns where it ends.
float draw_text(ImFont* font, float size, float x, float middle_y, ImU32 colour, const char* text) {
    const ui::UserText shown = ui::shown_text(text);
    ImGui::GetWindowDrawList()->AddText(font, size, ImVec2(std::round(x), std::round(middle_y - size * 0.5f)), colour, shown.c_str());
    return x + font->CalcTextSizeA(size, FLT_MAX, 0.f, shown.c_str()).x;
}
float text_width(ImFont* font, const char* text) { return font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.f, text).x; }

ImFont* small_font() { return fonts().status != nullptr ? fonts().status : ImGui::GetFont(); }

void tooltip(const char* text, const char* shortcut, const char* why) {
    if (!given(text) && why == nullptr) return;
    if (!ImGui::BeginItemTooltip()) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.f);
    if (given(text)) ImGui::TextUnformatted(ui::shown_text(text).c_str());
    if (why != nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        ImGui::TextUnformatted(ui::shown_text(why).c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    if (given(shortcut)) ImGui::TextDisabled("%s", shortcut);
    ImGui::EndTooltip();
}

void run_entry(Shell& s, const MenuEntry& entry) {
    if (entry.run != nullptr) entry.run(s);
    else if (entry.run_item != nullptr) entry.run_item(s, entry.item);
}
bool runs(const MenuEntry& entry) { return entry.run != nullptr || entry.run_item != nullptr; }

float g_popup_width = 0;   // of the open one, known from its first frame, which Dear ImGui keeps hidden

// Below the item drawn last, moved left where it would run off the screen. `fill` makes the rows when the popup opens and after a row that keeps it open.
template <class Fill>
void draw_popup(Shell& s, Fill&& fill) {
    const ImVec2 under(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + px(2));
    if (!ImGui::IsPopupOpen("##menu")) return;
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(std::max(std::min(under.x, screen->WorkPos.x + screen->WorkSize.x - g_popup_width - px(8)), screen->WorkPos.x), under.y));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, std::max(screen->WorkPos.y + screen->WorkSize.y - under.y - px(8), px(120))));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(5), px(5)));
    const bool shown = ImGui::BeginPopup("##menu", ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    if (!shown) return;
    if (ImGui::IsWindowAppearing() || g_rows_stale) {
        g_rows.clear();
        g_rows_stale = false;
        fill(g_rows);
    }
    draw_menu_entries(s, g_rows);
    const ImGuiWindow* popup = ImGui::GetCurrentWindow();
    g_popup_width = popup->DC.CursorMaxPos.x - popup->Pos.x + popup->WindowPadding.x + popup->ScrollbarSizes.x;
    ImGui::EndPopup();
}

float button_width(const Shell& s, const BarButton& button) {
    float w = text_width(small_font(), button.label);
    if (button.field != nullptr) return std::round(std::max(px(button.field_width), w) + px(kButtonPad));
    if (button.value != nullptr) w += px(4) + text_width(small_font(), button.value(s).c_str());
    if (button.entries != nullptr) w += px(14);
    return std::max(std::round(w + px(kButtonPad) * 2), px(kButtonLeastWidth));
}

// True on the frame it is pressed while it can run.
bool draw_button(const Shell& s, const BarButton& button, float w) {
    const char*  why = why_not(s, button.unavailable);
    const ImVec2 size(w, px(kButtonHeight));
    const bool   released = ImGui::InvisibleButton("##button", size);
    const bool   open = button.entries != nullptr && ImGui::IsPopupOpen("##menu");
    // While a dropdown is open ImGui gives its first outside click to nobody; on the bar it presses the button.
    const bool   past_menu = !open && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)
                             && GImGui->HoveredWindow == ImGui::GetCurrentWindow() && ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    const bool   pressed = released || past_menu;
    const bool   hovered = ImGui::IsItemHovered();
    const bool   on = button.checked != nullptr && button.checked(s);
    const ImVec2 at = ImGui::GetItemRectMin();
    const ImVec2 to = ImGui::GetItemRectMax();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    if (on || ((hovered || open) && why == nullptr)) draw->AddRectFilled(at, to, on ? tok::bg_selected : tok::bg_hover, px(5));
    if (on) draw->AddRect(at, to, tok::selected_ring, px(5));
    ImGui::RenderNavCursor(ImRect(at, to), ImGui::GetItemID());

    const ImU32 text = why != nullptr ? faded(tok::text) : on ? tok::text : tok::text_2;
    const ImU32 dim = why != nullptr ? faded(tok::text_dim) : tok::text_dim;
    ImFont*     icons = ImGui::GetFont();
    ImFont*     font = small_font();
    const float icon_w = icons->CalcTextSizeA(px(kIconSize), FLT_MAX, 0.f, button.icon).x;
    draw_text(icons, px(kIconSize), (at.x + to.x - icon_w) * 0.5f, at.y + px(17), why != nullptr ? faded(tok::text) : tok::text, button.icon);

    const std::string value = button.value != nullptr ? button.value(s) : std::string();
    float label_w = text_width(font, button.label);
    if (!value.empty()) label_w += px(4) + text_width(font, value.c_str());
    if (button.entries != nullptr) label_w += px(14);
    const float label_y = at.y + px(39);
    float       x = draw_text(font, font->FontSize, (at.x + to.x - label_w) * 0.5f, label_y, text, button.label);
    if (!value.empty()) x = draw_text(font, font->FontSize, x + px(4), label_y, dim, value.c_str());
    if (button.entries != nullptr) draw_text(icons, px(11), x + px(3), label_y, dim, ICON_LC_CHEVRON_DOWN);

    if (!open) tooltip(ui_text(button.id), button.shortcut != nullptr ? button.shortcut(s) : ui_shortcut(button.id), why);
    return pressed && why == nullptr;
}

void draw_field(Shell& s, const BarButton& button, float w) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  field_w = px(button.field_width);
    ImGui::SetCursorScreenPos(ImVec2(std::round(at.x + (w - field_w) * 0.5f), at.y + px(3)));
    ImGui::SetNextItemWidth(field_w);
    button.field(s);
    const float label_w = text_width(small_font(), button.label);
    draw_text(small_font(), small_font()->FontSize, at.x + (w - label_w) * 0.5f, at.y + px(39), tok::text_2, button.label);
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(w, px(kButtonHeight)));
    tooltip(ui_text(button.id), nullptr, nullptr);
}

MenuEntry as_entry(const Shell& s, const BarButton& button) {
    return {.icon = button.icon, .label = button.label, .run = button.run, .unavailable = button.unavailable, .checked = button.checked,
            .shortcut = button.shortcut != nullptr ? button.shortcut(s) : nullptr, .tip = button.id};
}

// What didn't fit, then More's own rows.
void fill_more(Shell& s, std::span<const BarButton* const> hidden, const BarButton* more, std::vector<MenuEntry>& out) {
    for (const BarButton* place : hidden) {
        const BarButton& button = *place;
        if (button.field != nullptr) continue;
        if (button.entries == nullptr) {
            out.push_back(as_entry(s, button));
            continue;
        }
        if (!out.empty()) out.push_back({});
        out.push_back({.label = button.label});
        button.entries(s, out);
        out.push_back({});
    }
    if (more == nullptr) return;
    if (!out.empty() && !out.back().label.empty()) out.push_back({});
    more->entries(s, out);
}

void say_why(Shell& s, const char* why) { message(s, why); }

void run_button_row(Shell& s, u64 key) {
    const BarButton& button = bar_buttons(static_cast<Bar>(key >> 32))[static_cast<std::size_t>(key & 0xFFFFFFFFu)];
    if (const char* why = why_not(s, button.unavailable)) say_why(s, why);
    else button.run(s);
}

std::vector<MenuEntry> g_found_entries;   // the dropdown rows behind the last collected search rows
void run_found_entry(Shell& s, u64 index) {
    if (index >= g_found_entries.size()) return;
    const MenuEntry entry = g_found_entries[static_cast<std::size_t>(index)];   // a copy: running it may collect again
    if (const char* why = why_not(s, entry.unavailable)) say_why(s, why);
    else run_entry(s, entry);
}

void collect_dropdown(Shell& s, const char* menu, void (*entries)(Shell&, std::vector<MenuEntry>&), std::vector<SearchRow>& out) {
    const std::size_t first = g_found_entries.size();
    entries(s, g_found_entries);
    for (std::size_t i = first; i < g_found_entries.size(); ++i) {
        const MenuEntry& entry = g_found_entries[i];
        if (runs(entry)) out.push_back({entry.icon, entry.label, menu, run_found_entry, i});
    }
}

}  // namespace

BarRegistration::BarRegistration(const BarButton& button) {
    BarSet& set = bar_set(button.bar);
    set.buttons.push_back(button);
    set.sorted = false;
}

void press_page_button(Shell& s, std::string_view name) {
    for (const BarButton& button : bar_buttons(current_bar())) {
        const std::string_view id = button.id;
        if (button.run == nullptr || id.substr(id.rfind('.') + 1) != name) continue;
        if (why_not(s, button.unavailable) == nullptr) button.run(s);
        return;
    }
}

SearchSource::SearchSource(void (*rows)(Shell&, std::vector<SearchRow>&)) { search_sources().push_back(rows); }

namespace {

void draw_field_row(Shell& s, const MenuEntry& entry, std::size_t id, float w, const char* why) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  h = std::max(px(kMenuRowHeight), ImGui::GetFrameHeight() + px(2));
    const ImU32  colour = why != nullptr ? faded(tok::text) : tok::text;
    if (given(entry.icon)) draw_text(ImGui::GetFont(), px(14), at.x + px(9), at.y + h * 0.5f, tok::text_dim, entry.icon);
    draw_text(ImGui::GetFont(), ImGui::GetFontSize(), at.x + px(34), at.y + h * 0.5f, colour, entry.label.c_str());
    ImGui::SetCursorScreenPos(ImVec2(at.x + w - px(5 + entry.field_width), std::round(at.y + (h - ImGui::GetFrameHeight()) * 0.5f)));
    ImGui::SetNextItemWidth(px(entry.field_width));
    ImGui::PushID(static_cast<int>(id));
    ImGui::BeginDisabled(why != nullptr);
    entry.field(s);
    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(w, h));
    tooltip(entry.tip != nullptr ? ui_text(entry.tip) : nullptr, nullptr, why);
}

// The row that was clicked, if any. Ids count from `first_id`.
const MenuEntry* draw_menu_column(Shell& s, std::span<const MenuEntry> entries, std::size_t first_id) {
    float label_w = 0;
    float shortcut_w = 0;
    for (const MenuEntry& entry : entries) {
        label_w = std::max(label_w, ImGui::CalcTextSize(entry.label.c_str()).x);
        if (entry.field != nullptr) shortcut_w = std::max(shortcut_w, px(entry.field_width + 12));
        if (given(entry.shortcut)) shortcut_w = std::max(shortcut_w, text_width(small_font(), entry.shortcut) + px(26));
    }
    const float w = std::max(px(9 + 16 + 9) + label_w + shortcut_w + px(9), px(kMenuLeastWidth));
    const float h = px(kMenuRowHeight);
    const MenuEntry* chosen = nullptr;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const MenuEntry& entry = entries[i];
        const bool       edge = i == 0 || i + 1 == entries.size() || entries[i - 1].label.empty();
        if (entry.label.empty()) {
            if (edge) continue;   // no line at either end, and never two together
            ImGui::Dummy(ImVec2(w, px(5)));
            const ImVec2 line = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(line.x + px(4), line.y), ImVec2(line.x + w - px(4), line.y), tok::border_open);
            ImGui::Dummy(ImVec2(w, px(5)));
            continue;
        }
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float  middle = at.y + h * 0.5f;
        if (!runs(entry) && entry.field == nullptr) {
            ImGui::Dummy(ImVec2(w, h));
            draw_text(small_font(), small_font()->FontSize, at.x + px(9), middle, tok::text_dim, entry.label.c_str());
            continue;
        }
        const char* why = why_not(s, entry.unavailable);
        if (entry.field != nullptr) {
            draw_field_row(s, entry, first_id + i, w, why);
            continue;
        }
        const bool  stays = entry.checked != nullptr || why != nullptr;
        ImGui::PushID(static_cast<int>(first_id + i));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, why != nullptr ? 0u : tok::bg_active);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, why != nullptr ? 0u : tok::bg_active);
        if (ImGui::Selectable("##row", false, stays ? ImGuiSelectableFlags_NoAutoClosePopups : 0, ImVec2(w, h)) && why == nullptr) chosen = &entry;
        ImGui::PopStyleColor(2);
        const bool  on = entry.checked != nullptr && entry.checked(s);
        const char* icon = on ? ICON_LC_CHECK : entry.icon;
        const auto  tone = [&](ImU32 colour) { return why != nullptr ? faded(colour) : colour; };
        if (given(icon)) draw_text(ImGui::GetFont(), px(14), at.x + px(9), middle, tone(on ? tok::accent : tok::text_dim), icon);
        draw_text(ImGui::GetFont(), ImGui::GetFontSize(), at.x + px(34), middle, tone(tok::text), entry.label.c_str());
        if (given(entry.shortcut))
            draw_text(small_font(), small_font()->FontSize, at.x + w - px(9) - text_width(small_font(), entry.shortcut), middle, tone(tok::text_dim),
                      entry.shortcut);
        tooltip(entry.tip != nullptr ? ui_text(entry.tip) : nullptr, nullptr, why);
        ImGui::PopID();
    }
    return chosen;
}

}  // namespace

void draw_menu_entries(Shell& s, std::span<const MenuEntry> entries) {
    const MenuEntry* chosen = nullptr;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    for (std::size_t from = 0; from < entries.size();) {
        std::size_t to = from + 1;
        while (to < entries.size() && !entries[to].new_column) ++to;
        if (from != 0) ImGui::SameLine(0.f, px(10));
        ImGui::BeginGroup();
        if (const MenuEntry* pressed = draw_menu_column(s, entries.subspan(from, to - from), from)) chosen = pressed;
        ImGui::EndGroup();
        from = to;
    }
    ImGui::PopStyleVar();
    if (chosen == nullptr) return;
    g_rows_stale = chosen->checked != nullptr;
    const MenuEntry entry = *chosen;
    note_search_used(entry.label);
    run_entry(s, entry);
}

std::vector<std::string_view> dropdown_ids() {
    std::vector<std::string_view> ids;
    for (const BarButton& button : bar_buttons(current_bar()))
        if (button.entries != nullptr) ids.push_back(button.id);
    for (const SideMenu& menu : g_side_menus) ids.push_back(menu.id);
    return ids;
}

void open_dropdown(std::string_view id) { g_dropdown_to_open = id; }

void draw_button_bar(Shell& s, Bar bar, float max_width) {
    const std::span<const BarButton> buttons = bar_buttons(bar);
    const float room = max_width > 0 ? max_width : ImGui::GetContentRegionAvail().x;
    const auto  more_at = std::ranges::find_if(buttons, is_more);
    const BarButton* more = more_at != buttons.end() && more_at->entries != nullptr ? &*more_at : nullptr;
    static const BarButton kAddedMore{.id = "bar.more", .icon = ICON_LC_ELLIPSIS, .label = kMore, .entries = [](Shell&, std::vector<MenuEntry>&) {}};

    const auto width_of = [&](std::span<const BarButton* const> row) {
        float w = 0;
        for (std::size_t i = 0; i < row.size(); ++i) w += button_width(s, *row[i]) + (i > 0 && row[i]->group != row[i - 1]->group ? px(kDividerWidth) : 0);
        return w;
    };
    std::vector<const BarButton*> shown, hidden;
    for (const BarButton& button : buttons) {
        if (&button != more && !button.if_room) shown.push_back(&button);
    }
    const float       more_w = button_width(s, more != nullptr ? *more : kAddedMore) + px(kDividerWidth);
    const std::size_t most = most_buttons(bar);
    const bool        fits = width_of(shown) + (more != nullptr ? more_w : 0) <= room && shown.size() + (more != nullptr ? 1 : 0) <= most;
    while (!fits && !shown.empty() && (width_of(shown) + more_w > room || shown.size() + 1 > most)) {
        hidden.insert(hidden.begin(), shown.back());
        shown.pop_back();
    }
    for (const BarButton& button : buttons) {
        if (!button.if_room) continue;
        std::vector<const BarButton*> with = shown;
        with.insert(std::ranges::upper_bound(with, &button), &button);   // `buttons` is in the bar's order
        if (fits && width_of(with) + more_w <= room) shown = std::move(with);
        else hidden.push_back(&button);
    }
    int group = shown.empty() ? 0 : shown.front()->group;
    ImGui::PushID("bar");
    ImGui::PushID(static_cast<int>(bar));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginGroup();
    const auto divide = [&] {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float  x = at.x + std::round(px(kDividerWidth) * 0.5f);
        ImGui::GetWindowDrawList()->AddLine(ImVec2(x, at.y - px(4)), ImVec2(x, at.y + px(kButtonHeight + 4)), tok::border);
        ImGui::Dummy(ImVec2(px(kDividerWidth), px(1)));
        ImGui::SameLine();
    };
    const BarButton* pressed = nullptr;
    for (const BarButton* place : shown) {
        const BarButton& button = *place;
        if (button.group != group) divide();
        group = button.group;
        const float w = button_width(s, button);
        ImGui::PushID(button.id);
        if (button.field != nullptr) {
            draw_field(s, button, w);
        } else if (draw_button(s, button, w) || asked_to_open(button.id)) {
            if (button.entries != nullptr) ImGui::OpenPopup("##menu");
            else pressed = &button;
        }
        if (button.entries != nullptr) draw_popup(s, [&](std::vector<MenuEntry>& rows) { button.entries(s, rows); });
        ImGui::PopID();
        ImGui::SameLine();
    }
    const bool hides = std::ranges::any_of(hidden, [](const BarButton* button) { return button->field == nullptr; });
    if (more != nullptr || hides) {
        const BarButton& button = more != nullptr ? *more : kAddedMore;
        if (!shown.empty() && button.group != group) divide();
        ImGui::PushID(button.id);
        if (draw_button(s, button, button_width(s, button)) || asked_to_open(button.id)) ImGui::OpenPopup("##menu");
        draw_popup(s, [&](std::vector<MenuEntry>& rows) { fill_more(s, hidden, more, rows); });
        ImGui::PopID();
    } else {
        ImGui::NewLine();
    }
    ImGui::EndGroup();
    ImGui::PopStyleVar();
    ImGui::PopID();
    ImGui::PopID();
    if (pressed != nullptr) pressed->run(s);
}

void open_button_menu(std::string_view id) { open_dropdown(id); }

void draw_menu_button(Shell& s, const char* id, const char* icon, const char* label, void (*entries)(Shell&, std::vector<MenuEntry>&)) {
    if (std::ranges::find(g_side_menus, std::string_view(id), &SideMenu::id) == g_side_menus.end()) g_side_menus.push_back({id, label, entries});
    ImGui::PushID(id);
    const float icon_w = given(icon) ? px(22) : 0;
    const float label_w = given(label) ? ImGui::CalcTextSize(label).x + px(6) : 0;
    const float h = px(kMenuRowHeight);
    if (ImGui::InvisibleButton("##button", ImVec2(px(9) + icon_w + label_w + px(11) + px(7), h)) || asked_to_open(id)) ImGui::OpenPopup("##menu");
    const ImVec2 at = ImGui::GetItemRectMin();
    const bool   lit = ImGui::IsItemHovered() || ImGui::IsPopupOpen("##menu");
    ImGui::GetWindowDrawList()->AddRectFilled(at, ImGui::GetItemRectMax(), lit ? tok::bg_active : tok::bg_raised, px(5));
    ImGui::RenderNavCursor(ImRect(at, ImGui::GetItemRectMax()), ImGui::GetItemID());
    const bool  greyed = (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
    const ImU32 colour = greyed ? tok::text_disabled : tok::text;
    const float middle = at.y + h * 0.5f;
    float       x = at.x + px(9);
    if (given(icon)) {
        draw_text(ImGui::GetFont(), px(15), x, middle, colour, icon);
        x += icon_w;
    }
    if (given(label)) x = draw_text(ImGui::GetFont(), ImGui::GetFontSize(), x, middle, colour, label) + px(6);
    draw_text(ImGui::GetFont(), px(11), x, middle, greyed ? tok::text_disabled : tok::text_dim, ICON_LC_CHEVRON_DOWN);
    if (!ImGui::IsPopupOpen("##menu")) tooltip(ui_text(id), ui_shortcut(id), nullptr);
    draw_popup(s, [&](std::vector<MenuEntry>& rows) { entries(s, rows); });
    ImGui::PopID();
}

void collect_search_rows(Shell& s, std::vector<SearchRow>& out) {
    g_found_entries.clear();
    for (const auto source : search_sources()) source(s, out);
    const Bar                        bar = current_bar();
    const std::span<const BarButton> buttons = bar_buttons(bar);
    for (std::size_t i = 0; i < buttons.size(); ++i) {
        const BarButton& button = buttons[i];
        if (button.field != nullptr) continue;   // its dropdown has the row
        if (button.entries != nullptr) collect_dropdown(s, button.label, button.entries, out);
        else out.push_back({button.icon, button.label, "Button bar", run_button_row, static_cast<u64>(bar) << 32 | i});
    }
    for (const SideMenu& menu : g_side_menus)
        if (std::string_view(menu.id) != "title.undo_steps") collect_dropdown(s, menu.label, menu.entries, out);   // a step of the undo list is no place to go
}

namespace layout_detail {

void bar_problems(std::vector<std::string>& out) {
    for (std::size_t b = 0; b < kBarCount; ++b) {
        const Bar                        bar = static_cast<Bar>(b);
        const std::span<const BarButton> buttons = bar_buttons(bar);
        const std::size_t always = static_cast<std::size_t>(std::ranges::count(buttons, false, &BarButton::if_room));
        if (always > most_buttons(bar))
            out.push_back("bar " + std::to_string(b) + " has " + std::to_string(always) + " buttons; at most " + std::to_string(most_buttons(bar)));
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            if ((buttons[i].run != nullptr) + (buttons[i].entries != nullptr) + (buttons[i].field != nullptr) != 1)
                out.push_back(std::string(buttons[i].id) + " needs one of run, entries and field");
            for (std::size_t j = i + 1; j < buttons.size(); ++j) {
                if (std::strcmp(buttons[i].label, buttons[j].label) == 0 || std::strcmp(buttons[i].id, buttons[j].id) == 0)
                    out.push_back(std::string("two buttons on one bar share a name: ") + buttons[i].id + " and " + buttons[j].id);
            }
        }
    }
}

}  // namespace layout_detail

}  // namespace echo::shell
