// The Add popover (+ Add and Shift+A): a search box, the categories on the left, their rows on the right.
#include "add_popup.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <ui/name_rank.hpp>

#include "library_panel.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "placement_vary.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "ui_test_hooks.hpp"
#include "viewport_hooks.hpp"

namespace echo::shell {
namespace {

struct Popover {
    bool                                     requested{};
    AddPlace                                 place;
    ImVec2                                   anchor{};
    ImVec2                                   pivot{};
    std::size_t                              group{};
    char                                     search[64]{};
    std::string                              searched;
    std::array<AddItem, std::size(kAddCatalog)> matches{};
    std::size_t                              match_count{};
    std::vector<const AddRow*>               row_matches;   // registered rows; refilled only when the search changes
    bool                                     focus_search{};
    AddPopupStats                            stats;
    std::vector<AddRowRect>                  row_rects;     // by index in registered_add_rows()
};

Popover& popover() {
    static Popover p;
    return p;
}

constexpr const char* kPopoverId = "##add_popover";

ImGuiID popover_id() { return ImHashStr(kPopoverId); }

bool contains_folded(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    for (std::size_t i = 0; i + needle.size() <= text.size(); ++i) {
        std::size_t k = 0;
        while (k < needle.size() && std::tolower(static_cast<unsigned char>(text[i + k])) == std::tolower(static_cast<unsigned char>(needle[k]))) ++k;
        if (k == needle.size()) return true;
    }
    return false;
}

void refilter(Popover& p) {
    if (p.searched == p.search) return;
    p.searched = p.search;
    p.match_count = 0;
    for (const AddEntry& e : kAddCatalog) {
        if (add_row_listed(e.id) && (contains_folded(e.label, p.searched) || contains_folded(e.category, p.searched)))
            p.matches[p.match_count++] = e.id;
    }
    std::ranges::stable_sort(std::span(p.matches.data(), p.match_count), {}, [&](AddItem item) { return ui::name_rank(add_entry(item).label, p.searched); });
    p.row_matches.clear();
    for (const AddRow& r : registered_add_rows())
        if (contains_folded(r.label, p.searched) || contains_folded(r.category, p.searched)) p.row_matches.push_back(&r);
}

// Rows run from inside a child window, where a menu item does not close the popover itself.
void draw_rows(Shell& s, Popover& p, std::span<const AddItem> rows) {
    for (const AddItem item : rows) {
        ++p.stats.rows_drawn;
        if (draw_add_row(s, item, p.place)) ImGui::CloseCurrentPopup();
    }
}

void draw_registered_rows(Shell& s, Popover& p, std::span<const AddRow> rows) {
    const std::span<const AddRow> all = registered_add_rows();
    p.row_rects.resize(all.size());
    for (const AddRow& row : rows) {
        ++p.stats.rows_drawn;
        const ImVec2 top = ImGui::GetCursorScreenPos();
        const float  right = top.x + ImGui::GetContentRegionAvail().x;
        const bool   ran = draw_registered_add_row(s, row, p.place);
        // The cursor, not the last item: a Submenu row draws its choices after its own item.
        const float  bottom = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y;
        const ImRect clip = ImGui::GetCurrentWindow()->ClipRect;
        p.row_rects[static_cast<std::size_t>(&row - all.data())] = {ImGui::GetFrameCount(), std::max(top.x, clip.Min.x),
                                                                     std::max(top.y, clip.Min.y), std::min(right, clip.Max.x),
                                                                     std::min(bottom, clip.Max.y)};
        if (ran) ImGui::CloseCurrentPopup();
    }
}

void draw_body(Shell& s, Popover& p) {
    if (p.focus_search) {
        ImGui::SetKeyboardFocusHere();
        p.focus_search = false;
    }
    ImGui::SetNextItemWidth(-1.f);
    kit::SearchField("##add_search", p.search, sizeof p.search, "Search everything you can add", "Shift+A");
    refilter(p);
    const float height = px(320);
    if (p.search[0] != '\0') {
        ImGui::BeginChild("##add_found", ImVec2(0.f, height));
        if (p.match_count == 0 && p.row_matches.empty()) kit::EmptyState(ICON_LC_SEARCH, "Nothing matches", "Try another word, or browse the categories.");
        draw_rows(s, p, std::span<const AddItem>(p.matches.data(), p.match_count));
        for (const AddRow* row : p.row_matches) draw_registered_rows(s, p, std::span<const AddRow>(row, 1));
        ImGui::EndChild();
        return;
    }
    const std::span<const AddGroup> groups = add_groups();
    ImGui::BeginChild("##add_categories", ImVec2(px(180), height));
    for (std::size_t g = 0; g < groups.size(); ++g) {
        ImGui::PushID(static_cast<int>(g));
        if (kit::NavItem(ui::shown_text(groups[g].name.data()), g == p.group)) p.group = g;
        ImGui::PopID();
    }
    const std::span<const std::string> added = registered_add_categories();
    for (std::size_t k = 0; k < added.size(); ++k) {
        ImGui::PushID(static_cast<int>(groups.size() + k));
        if (kit::NavItem(ui::shown_text(added[k].c_str()), groups.size() + k == p.group)) p.group = groups.size() + k;
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##add_items", ImVec2(0.f, height));
    if (p.group >= groups.size() && p.group - groups.size() < added.size()) {
        draw_registered_rows(s, p, registered_add_rows_in(added[p.group - groups.size()]));
        ImGui::EndChild();
        return;
    }
    const AddGroup& group = groups[p.group < groups.size() ? p.group : 0];
    std::array<AddItem, std::size(kAddCatalog)> rows{};
    std::size_t                                 count = 0;
    for (const AddItem item : add_group_items(group))
        if (add_row_listed(item)) rows[count++] = item;
    draw_rows(s, p, std::span<const AddItem>(rows.data(), count));
    draw_registered_rows(s, p, registered_add_rows_in(group.name));
    if (group.name == add_entry(AddItem::LightStrip).category && s.session().is_open()) {
        ImGui::Separator();
        draw_content_light_strip(s);
        draw_content_screen_strip(s);
    }
    ImGui::EndChild();
}

}  // namespace

void open_add_popup(Shell&, const AddPlace& place) {
    if (ask_new_home("add_popup")) return;
    Popover& p = popover();
    p.requested = true;
    p.place = place;
    p.anchor = ImGui::GetIO().MousePos;
    p.pivot = ImVec2(0.f, 0.f);
    p.search[0] = '\0';
    p.focus_search = true;
}

void set_add_category(AddItem item) {
    const std::span<const AddGroup> groups = add_groups();
    for (std::size_t g = 0; g < groups.size(); ++g) {
        const std::span<const AddItem> items = add_group_items(groups[g]);
        if (std::ranges::find(items, item) != items.end()) popover().group = g;
    }
}

void set_add_category_name(std::string_view category) {
    const std::span<const AddGroup> groups = add_groups();
    for (std::size_t g = 0; g < groups.size(); ++g)
        if (groups[g].name == category) {
            popover().group = g;
            return;
        }
    const std::span<const std::string> added = registered_add_categories();
    for (std::size_t k = 0; k < added.size(); ++k)
        if (added[k] == category) popover().group = groups.size() + k;
}

void draw_add_popup(Shell& s) {
    Popover& p = popover();
    const ImGuiID id = popover_id();
#ifdef IMGUI_ENABLE_TEST_ENGINE
    if (ui_test::take_open_request(kPopoverId)) open_add_popup(s, {});
#endif
    if (p.requested) {
        p.requested = false;
        ImGui::OpenPopupEx(id, ImGuiPopupFlags_None);
        ImGui::SetNextWindowPos(p.anchor, ImGuiCond_Always, p.pivot);
    }
    p.stats.open = false;
    if (!ImGui::IsPopupOpen(id, ImGuiPopupFlags_None)) return;
    ImGui::SetNextWindowSize(ImVec2(px(600), 0.f));
    if (!ImGui::BeginPopupEx(id, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings)) return;
    p.stats.open = true;
    p.stats.rows_drawn = 0;
    p.stats.frame = ImGui::GetFrameCount();
    draw_body(s, p);
    const PlacementVary& vary = placement_vary(s);
    if (vary.random_turn || vary.random_size) kit::TextDisabled(kit::format("%s", ui_text("add.vary_props_only")));
    ImGui::EndPopup();
}

void draw_viewport_add_button(Shell& s, ImRect vp) {
    if (!s.session().is_open()) return;
    const float pad = px(kit::size::space[5]);
    ImGui::SetCursorScreenPos(ImVec2(vp.Min.x + pad, vp.Max.y - pad - px(kit::size::button_sm_h)));
    if (kit::Button(ICON_LC_PLUS "  Add", kit::Kind::Secondary, kit::Size::Sm, "viewport.add")) {
        open_add_popup(s, {});
        Popover& p = popover();
        p.anchor = ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMin().y - px(4));
        p.pivot = ImVec2(0.f, 1.f);
    }
}

}  // namespace echo::shell
