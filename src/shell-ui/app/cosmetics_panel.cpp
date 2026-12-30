// The Cosmetics panel (FW-COSMETICS 3.6): the game's cosmetics by family, with real names and search; "Show on selected
// display", "Make a copy" (gate cosmetics.copy) and the map's own copies. Each control is an agent op as well
// (gui_actions_fw_cosmetics.inc): display.set_slot, create {from:{reward_copy}}, set_fields display_name and
// cosmetics.remove_copy. --selftest-fw-cosmetics clicks them.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <imgui.h>

#include <ui/controller.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/names.hpp>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>

#include "add_popup.hpp"
#include "file_editor_api.hpp"
#include "frame_hooks.hpp"
#include "panels.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr std::string_view kCustomizationType = "CR15NetCustomizationCRWin10";
constexpr std::string_view kHeraldryType = "CR15HeraldryCRWin10";

struct SlotChoices {
    u64              slot{};
    std::vector<u64> items;
};

// What the panel draws from, rebuilt only when the selection or the map changes, never per frame.
struct Derived {
    u64                         generation{~u64{}};
    u64                         revision{~u64{}};
    std::optional<ActorId>      actor;
    bool                        display{};   // the selected object owns a cosmetic display row
    std::vector<SlotChoices>    slots;
    std::vector<ui::RewardCopy> copies;
    u64                         heraldry{};   // the level's heraldry table; 0 when it carries none
};

struct View {
    std::string                  family;   // empty: every family
    char                         search[64]{};
    std::string                  filter_key{"\x01"};
    const ui::CosmeticCatalog*   filtered{};
    std::vector<std::size_t>     rows;
    u64                          picked{};        // a catalog item
    u64                          picked_copy{};   // one of the map's copies
    bool                         equip_opened{};   // the last Open equip slots opened the file
    Derived                      derived;
};
View g_view;

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) toast(s, LogLevel::Warning, d.message);
}

void record(const std::string& key) {
    if (click_rect_recording()) record_click_rect(key);
}

// The level's display rows, read again only when its carried display files change, as the Inspector caches them.
const ui::CosmeticDisplays& stock_displays(const ui::EditorSession& session) {
    using Key = std::pair<decltype(model::CarriedFile::locator), u64>;
    static std::vector<Key>     key;
    static ui::CosmeticDisplays cached;
    std::vector<Key>            now;
    for (const model::CarriedFile& file : session.carried().files)
        if (file.type_name == kCustomizationType || file.type_name == kHeraldryType) now.emplace_back(file.locator, static_cast<u64>(file.size));
    if (now != key) {
        key = std::move(now);
        cached = key.empty() ? ui::CosmeticDisplays{} : ui::read_cosmetic_displays(session.carried(), session.corpus());
    }
    return cached;
}

void refresh(Shell& s) {
    ui::EditorController&        c = s.controller;
    const std::optional<ActorId> actor = c.selection().primary();
    Derived&                     d = g_view.derived;
    if (d.generation == c.document_generation() && d.revision == c.edit_revision() && d.actor == actor) return;
    d = Derived{};
    d.generation = c.document_generation();
    d.revision = c.edit_revision();
    d.actor = actor;
    const ui::EditorSession& session = c.session();
    d.copies = ui::reward_copies(c.document());
    for (const model::CarriedFile& file : session.carried().files)
        if (file.type_name == kHeraldryType) d.heraldry = static_cast<u64>(file.name);
    const model::Actor* a = actor ? model::find_actor(c.document(), *actor) : nullptr;
    if (a == nullptr) return;
    const ui::CosmeticDisplays mine = ui::displays_with_picks(stock_displays(session), static_cast<u64>(a->nodeid), ui::slot_edits_of(*a));
    const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(session.corpus());
    for (const codecs::CustomizationRow& row : mine.customization)
        for (const codecs::CosmeticSlot& slot : row.slots) {
            d.display = true;
            d.slots.push_back({slot.slot, ui::slot_item_choices(session.names(), slot.slot, c.document(), catalog)});
        }
}

// The selected display's first slot whose picker offers `item`; 0 when none does. The Inspector's per-slot pickers
// reach every other slot.
u64 slot_offering(u64 item) {
    for (const SlotChoices& slot : g_view.derived.slots)
        if (std::ranges::find(slot.items, item) != slot.items.end()) return slot.slot;
    return 0;
}

// Why "Show on selected display" cannot show `item`; nullptr when it can.
const char* show_refusal(u64 item) {
    const Derived& d = g_view.derived;
    if (item == 0) return "Pick an item first.";
    if (!d.actor) return "Select a cosmetic display in the level first.";
    if (!d.display) return "The selected object is not a cosmetic display.";
    if (slot_offering(item) == 0) return "The selected display has no slot of this item's family.";
    return nullptr;
}

void show_on_display(Shell& s, u64 item) {
    report(s, ui::set_display_slot(s.controller, *g_view.derived.actor, slot_offering(item), item));
}

void draw_families(const ui::CosmeticCatalog& catalog) {
    if (kit::NavItem("All", g_view.family.empty())) g_view.family.clear();
    for (const std::string& family : catalog.families)
        if (kit::NavItem(ui::shown_text(family.c_str()), g_view.family == family)) g_view.family = family;
}

void filter(const ui::CosmeticCatalog& catalog) {
    std::string key = g_view.family;
    key += '\0';
    key += g_view.search;
    if (key == g_view.filter_key && g_view.filtered == &catalog) return;
    g_view.filter_key = std::move(key);
    g_view.filtered = &catalog;
    g_view.rows = ui::filter_catalog(catalog, g_view.family, g_view.search);
}

void draw_catalog(Shell& s, const ui::CosmeticCatalog& catalog) {
    kit::SearchField("##cosmetics_search", g_view.search, sizeof(g_view.search), "Search cosmetics by name");
    filter(catalog);
    const char* show_why = show_refusal(g_view.picked);
    if (kit::Button("Show on selected display", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(show_why))) show_on_display(s, g_view.picked);
    record("cosmetics.show_item");
    ImGui::SameLine();
    const std::string copy_gate_why =
        ui::evidence::feature_offered(ui::feature_keys::kCosmeticsCopy) ? std::string() : ui::evidence::not_offered_why(ui::feature_keys::kCosmeticsCopy);
    const char* copy_why = !copy_gate_why.empty() ? copy_gate_why.c_str() : g_view.picked == 0 ? "Pick an item first." : nullptr;
    if (kit::Button("Make a copy", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(copy_why))) {
        const Result<u64> made = ui::make_reward_copy(s.controller, g_view.picked);
        if (made.ok()) g_view.picked_copy = made.value();
        else report(s, Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())));
    }
    record("cosmetics.make_copy");
    if (const std::string_view note = ui::evidence::feature_note(ui::feature_keys::kCosmeticsCopy); copy_gate_why.empty() && !note.empty())
        kit::TextWrapped(kit::format("%s", ui::kCopyMayNotShow.data()));
    if (g_view.rows.empty()) {
        kit::EmptyState(ICON_LC_SEARCH_X, "No cosmetics match", "Try another word, or pick All.");
        return;
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(g_view.rows.size()));
    while (clipper.Step())
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::CatalogItem& item = catalog.items[g_view.rows[static_cast<std::size_t>(i)]];
            kit::ListRowOpts opts;
            opts.trailing = ui::shown_text(item.name.c_str());
            opts.selected = item.id == g_view.picked;
            const std::string id = "##item" + item.name;
            if (kit::ListRow(ui::shown_text(id.c_str()), ui::shown_text(item.display.empty() ? item.name.c_str() : item.display.c_str()), opts)) g_view.picked = item.id;
            record("cosmetics.item." + item.name);
        }
}

// The picked copy's display name, the name players see; committed as one undo step when the field loses focus.
void draw_copy_rename(Shell& s, const ui::RewardCopy& copy) {
    std::string name = copy.display;
    const bool  typed = text_field(kit::label("Display name##copy_name"), name);
    record("cosmetics.copy_name");
    if (!typed) return;
    if (const Status renamed = ui::set_reward_copy_display(s.controller, copy.key, name); !renamed.ok()) refuse_field(renamed.diagnostics().front().message);
}

void draw_copies(Shell& s) {
    kit::PageHeading("This map's copies");
    const std::vector<ui::RewardCopy>& copies = g_view.derived.copies;
    if (copies.empty()) {
        kit::EmptyState(ICON_LC_COPY, "No copies yet", "Pick an item and press Make a copy to give this map its own version of it.");
        return;
    }
    for (const ui::RewardCopy& copy : copies) {
        kit::ListRowOpts opts;
        opts.trailing = ui::shown_text(copy.name.c_str());
        opts.selected = copy.key == g_view.picked_copy;
        const std::string id = "##copy" + copy.name;
        if (kit::ListRow(ui::shown_text(id.c_str()), ui::shown_text(copy.display.c_str()), opts)) g_view.picked_copy = copy.key;
        record("cosmetics.copy." + copy.name);
    }
    const auto  picked = std::ranges::find(copies, g_view.picked_copy, &ui::RewardCopy::key);
    const char* pick_why = picked != copies.end() ? nullptr : "Pick one of this map's copies first.";
    if (picked != copies.end()) draw_copy_rename(s, *picked);
    const char* show_why = picked != copies.end() ? show_refusal(g_view.picked_copy) : pick_why;
    if (kit::Button("Show copy on selected display", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(show_why)))
        show_on_display(s, g_view.picked_copy);
    record("cosmetics.show_copy");
    ImGui::SameLine();
    if (kit::Button("Remove copy", kit::Kind::Danger, kit::Size::Md, nullptr, ui::shown_text(pick_why))) {
        report(s, ui::remove_reward_copy(s.controller, g_view.picked_copy));
        g_view.picked_copy = 0;
    }
    record("cosmetics.remove_copy");
}

void draw_links(Shell& s) {
    static const u64 equip_slots = static_cast<u64>(rad_hash("equip_slots"));
    if (kit::Button("Open equip slots", kit::Kind::Tertiary)) {
        const Status opened = open_in_file_editor(s, equip_slots, FileView::Form);
        g_view.equip_opened = opened.ok();
        report(s, opened);
    }
    record("cosmetics.open_equip_slots");
    ImGui::SameLine();
    const char* heraldry_why = g_view.derived.heraldry == 0 ? "This level carries no heraldry table." : nullptr;
    if (kit::Button("Open heraldry", kit::Kind::Tertiary, kit::Size::Md, nullptr, ui::shown_text(heraldry_why)))
        report(s, open_in_file_editor(s, g_view.derived.heraldry, FileView::Viewer));
}

}  // namespace

// The Map settings window's Players: the families beside the list. It fills the room it is given.
void draw_cosmetics_panel(Shell& s) {
    if (!s.controller.session().is_open()) {
        kit::EmptyState(ICON_LC_PALETTE, "No level open", "Open a level to show cosmetics on its displays and make copies.");
        return;
    }
    const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(s.controller.session().corpus());
    if (catalog.items.empty()) {
        kit::EmptyState(ICON_LC_PALETTE, "No cosmetics list", ui::shown_text(catalog.unread.empty() ? "The game's cosmetics list is empty." : catalog.unread.c_str()));
        return;
    }
    refresh(s);
    draw_links(s);
    const float families_w = px(kit::size::label_col_wide);
    ImGui::BeginChild("##cosmetic_families", ImVec2(families_w, 0), ImGuiChildFlags_Borders);
    draw_families(catalog);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##cosmetic_items", ImVec2(0, 0));
    draw_catalog(s, catalog);
    ImGui::Separator();
    draw_copies(s);
    ImGui::EndChild();
}

// Map settings > Players: the same list in one narrow column, the families as a dropdown.
void draw_outfits(Shell& s) {
    const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(s.controller.session().corpus());
    if (catalog.items.empty()) {
        kit::TextWrapped(kit::format("%s", catalog.unread.empty() ? "The game's outfit list is empty." : catalog.unread.c_str()));
        return;
    }
    refresh(s);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label("##outfit_family"), kit::opt_text(g_view.family.empty() ? "All kinds" : g_view.family.c_str()))) {
        const std::string before = g_view.family;
        draw_families(catalog);
        if (g_view.family != before) ImGui::CloseCurrentPopup();
        ImGui::EndCombo();
    }
    ImGui::BeginChild("##outfits", ImVec2(0, px(280)), ImGuiChildFlags_Borders);
    draw_catalog(s, catalog);
    ImGui::EndChild();
    draw_copies(s);
    if (!begin_section("outfits.files", "For experts: the game's outfit files")) return;
    draw_links(s);
    end_section();
}

namespace {

const PanelRegistration kCosmeticsPanel{{.id = "Cosmetics",
                                         .title = "Cosmetics",
                                         .icon = ICON_LC_PALETTE,
                                         .slot = DockSlot::Right,
                                         .order = 40,
                                         .body = draw_cosmetics_panel,
                                         .starts_closed = true}};

}  // namespace
}  // namespace echo::shell
