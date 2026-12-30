#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/codecs/collision_model.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/backdrop_edits.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/inherited_list.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>
#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "level_rules_shared.hpp"
#include "level_sections.hpp"
#include "maps_window.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

using namespace level_rules;

namespace {

// The parents a map author has reason to pick; any other value a project carries is shown as is.
struct ParentChoice {
    const char* level;
    const char* label;
};
constexpr std::array kParents{
    ParentChoice{"r14_glb_global_mp", "r14_glb_global_mp  (multiplayer)"},
    ParentChoice{"mpl_combat_war_room", "mpl_combat_war_room  (stock combat maps)"},
};

constexpr std::string_view kDefaultHostCopySuffix = "_custom";

bool g_name_jump = false;

}  // namespace

std::string rename_level(Shell& s, const std::string& typed) {
    if (std::string why = typed.empty() ? std::string() : refuse_map_name(s, typed); !why.empty()) return why;
    const Status renamed = ui::gamemode::rename_map(s.controller, typed);
    for (const Diagnostic& d : renamed.diagnostics()) {
        if (d.severity == Severity::Blocking) return d.message;
    }
    return {};
}

void open_level_name(Shell&) {
    g_name_jump = true;
    show_panel("LevelRules");
}

void draw_name(Shell& s, float label_w) {
    RulesUi& ui = rules_ui();
    if (std::exchange(g_name_jump, false)) ImGui::SetScrollHereY(0.f);
    row_label("Map name", label_w);
    if (!ui.name_editing) std::snprintf(ui.name.data(), ui.name.size(), "%s", s.session().map_name().c_str());
    const std::string hint = default_map_name(s);
    ImGui::SetNextItemWidth(-1);
    kit::InputTextWithHint(kit::label("##rules_name"), kit::opt_text(hint.c_str()), ui.name.data(), ui.name.size(), ImGuiInputTextFlags_CharsNoBlank);
    ui.name_editing = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        ui.name_error = rename_level(s, ui.name.data());
    }
    item_tooltip("level_rules.name");
    if (!ui.name_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped(kit::format("%s", ui.name_error.c_str()));
        ImGui::PopStyleColor();
    }
}

void draw_parent(Shell& s, float label_w) {
    row_label("Built on", label_w);
    const std::string current = s.session().settings().parent_level_name.value_or("");
    const std::optional<std::string>& host = s.session().settings().host_level_name;
    ImGui::SetNextItemWidth(-1);
    kit::BeginDisabled(host.has_value(), "why.level.parent_from_host");
    if (kit::BeginCombo(kit::label("##rules_parent"), kit::opt_text(current.empty() ? "(none: a root level)" : current.c_str()))) {
        for (const ParentChoice& choice : kParents) {
            if (kit::Selectable(kit::label(choice.label), current == choice.level)) s.controller.set_parent_level(choice.level);
        }
        ImGui::EndCombo();
    }
    kit::EndDisabled();
    item_tooltip("level_rules.parent");
    if (host) {
        dim_text(("Set by the part of the level it replaces inside " + *host + ": change Loads inside below to change it.").c_str());
    } else if (!current.empty() && current != kParents[0].level) {
        dim_text(ui_text("level_rules.parent_other"));
    }
}

// A custom map can load inside a stock host in place of one of its sub-levels (set in New Map, changed here).
// While hosted, its parent is the replaced sub-level's, so the parent row is locked.
void draw_host(Shell& s, RulesUi& rules, float label_w) {
    const persist::ProjectSettings& settings = s.session().settings();
    if (!rules.hosts) rules.hosts = ui::stock_hosts(s.levels);
    const std::string host = settings.host_level_name.value_or("");
    const std::string replaces = settings.replaces_sublevel.value_or("");
    const auto change = [&](std::string next_host, std::string next_replaces) {
        const Status changed = s.session().change_host(next_host, next_replaces);
        rules.host_error = changed.ok() ? std::string() : changed.diagnostics().front().message;
        if (!changed.ok()) return;
        if (next_host.empty()) log(s, LogLevel::Info, settings.level_name + " is its own level again; Play starts it by its own name.");
        else log(s, LogLevel::Info, settings.level_name + " loads inside " + next_host + " in place of " + next_replaces + "; Play starts "
                                       + next_host + ". It is built on " + settings.parent_level_name.value_or("(none)") + ".");
    };
    row_label("Loads inside", label_w);
    ImGui::SetNextItemWidth(-1);
    if (kit::BeginCombo(kit::label("##rules_host"), kit::opt_text(host.empty() ? "Its own level" : host.c_str()))) {
        if (kit::Selectable(kit::label("Its own level"), host.empty()) && !host.empty()) change({}, {});
        for (const ui::HostChoice& choice : *rules.hosts) {
            if (kit::Selectable(kit::label(choice.host.c_str()), choice.host == host) && choice.host != host && !choice.sublevels.empty())
                change(choice.host, choice.sublevels.front());
        }
        ImGui::EndCombo();
    }
    item_tooltip("newmap.host");
    if (!host.empty()) {
        const auto it = std::ranges::find(*rules.hosts, host, &ui::HostChoice::host);
        row_label("Replaces", label_w);
        ImGui::SetNextItemWidth(-1);
        if (kit::BeginCombo(kit::label("##rules_replaces"), kit::opt_text(replaces.empty() ? "(choose a part of that level)" : replaces.c_str()))) {
            if (it != rules.hosts->end()) {
                for (const std::string& sublevel : it->sublevels) {
                    if (kit::Selectable(kit::label(sublevel.c_str()), sublevel == replaces) && sublevel != replaces) change(host, sublevel);
                }
            }
            ImGui::EndCombo();
        }
        item_tooltip("newmap.replaces");
        bool in_place = !settings.host_copy_suffix;
        const std::string place_label = "Replace the game's own " + replaces;
        if (kit::Checkbox(kit::label(place_label.c_str()), &in_place)) {
            // Check the switch the way Play and export will, so a refusal shows its reason here instead of at Play.
            persist::ProjectSettings next = settings;
            next.host_copy_suffix = in_place ? std::nullopt : std::optional(std::string(kDefaultHostCopySuffix));
            const Result<std::string> checked = ui::hosted_play_name(next, settings.level_name);
            if (!checked.has_value()) {
                rules.host_error = checked.diagnostics().empty()
                                       ? "This change was refused, but no reason was given."
                                       : (in_place ? "Can't replace the game's own " : "Can't use a copy of ") + (in_place ? replaces : host)
                                             + ": " + checked.diagnostics().front().message;
                log(s, LogLevel::Warning, rules.host_error);
            } else {
                rules.host_error.clear();
                s.session().set_host(host, replaces, in_place ? std::string() : std::string(kDefaultHostCopySuffix));
                log(s, LogLevel::Info, in_place ? settings.level_name + " now replaces stock " + replaces + " inside " + host + "."
                                                : settings.level_name + " now loads inside a custom copy of " + host + "; stock " + host
                                                      + " stays as it is.");
            }
        }
        item_tooltip(in_place ? "newmap.replace_in_place" : "newmap.host_copy");
        if (settings.host_copy_suffix) {
            const std::string copy = ui::host_copy_name(host, *settings.host_copy_suffix);
            dim_text(("Play starts " + copy + ", a custom copy of " + host + " that loads this map; the game's " + host + " stays as it is.").c_str());
        }
    }
    if (!rules.host_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped(kit::format("%s", rules.host_error.c_str()));
        ImGui::PopStyleColor();
    }
}

// The backdrop's picture, then what was done to single pieces of it.
void draw_backdrop(Shell& s) {
    kit::SubHeading("Backdrop");
    draw_map_backdrop(s);
    const model::Document&                   doc = s.controller.document();
    const std::vector<model::BackdropPiece>& hidden = doc.hidden_backdrop;
    const bool                               none = map_has_no_backdrop(s);
    if (!doc.backdrop_source.level.empty()) {
        std::string about = "Players can fly through it.";
        if (!codecs::stock_world_removed(doc)) about += " This level's own backdrop is gone, and the game now draws every object from everywhere, so a large map can run slower.";
        about += " Some backdrops have pieces in the middle of the map too, Dyson's a black wall: hide those in Scene > Level backdrop.";
        dim_text(about.c_str());
    }
    if (!none && !hidden.empty()) {
        dim_text((std::to_string(hidden.size()) + " backdrop piece(s) hidden.").c_str());
        ImGui::SameLine();
        if (kit::Button("Show all##backdrop_pieces", kit::Kind::Secondary, kit::Size::Sm)) show_every_backdrop_piece(s);
    }
    if (const std::size_t deleted = doc.deleted_backdrop.size(); deleted > 0) {
        dim_text((std::to_string(deleted) + " backdrop piece(s) deleted.").c_str());
        ImGui::SameLine();
        const std::string restore = "Restore deleted pieces (" + std::to_string(deleted) + ")##backdrop_deleted";
        if (kit::Button(ui::shown_text(restore.c_str()), kit::Kind::Secondary, kit::Size::Sm)) {
            report_status(s, s.controller.restore_deleted_backdrop());
            redraw_viewport(s);
        }
    }
    if (const std::size_t swaps = doc.backdrop_materials.size(); swaps > 0) {
        dim_text((std::to_string(swaps) + " backdrop material swap(s).").c_str());
        ImGui::SameLine();
        if (kit::Button("Reset materials##backdrop_materials", kit::Kind::Secondary, kit::Size::Sm)) {
            report_status(s, s.controller.reset_backdrop_materials());
            redraw_viewport(s);
        }
    }
    if (!none) dim_text("Click a part of the backdrop in the map, or in Scene > Level backdrop, to hide it, delete it or give it another material. A backdrop can't be moved, turned or tinted.");
}

// Three plain numbers; 0 keeps the game's own size. The ceilings are the loader's.
void draw_engine_limits(Shell& s, float label_w) {
    kit::SubHeading("Memory limits");
    dim_text("Leave these at 0 unless Export warns that this map may run out of memory, or the game closes with "
             "\"Stack allocator ran out of memory\". Then raise Working memory a little. Each MB more takes about 15 MB on every PC that plays the map.");
    kfclvl::EngineLimits limits = s.session().engine_limits();
    struct Row {
        const char*    label;
        const char*    id;
        std::uint32_t* value;
        std::uint32_t  stock;
        std::uint32_t  ceiling;
        const char*    unit;
        const char*    tip;
    };
    constexpr std::size_t kRows = 3;
    const Row             rows[kRows]{
        {"Working memory (MB)", "##limits_thread", &limits.thread_scratch_mb, kfclvl::kStockThreadScratchMb,
         kfclvl::kCeilingThreadScratchMb, " MB", "What the game may use while it loads and draws the map. Game: 3 MB. 0 = the game's size."},
        {"Physics memory (MB)", "##limits_zone", &limits.physics_zone_stack_mb, kfclvl::kStockPhysicsZoneStackMb,
         kfclvl::kCeilingPhysicsZoneStackMb, " MB", "What the game may use for collisions and moving things. Game: 8 MB. 0 = the game's size."},
        {"Pieces of memory", "##limits_allocs", &limits.stack_max_allocs, kfclvl::kStockStackMaxAllocs,
         kfclvl::kCeilingStackMaxAllocs, "", "How many pieces the working memory may be split into. Game: 8192. 0 = the game's number."},
    };
    bool changed = false;
    for (std::size_t i = 0; i < kRows; ++i) {
        const Row& r = rows[i];
        row_label(r.label, label_w);
        const double shown = *r.value;
        NumberEdit   typed;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.0f);
        if (number_field(kit::label(r.id), shown, {.decimals = 0}, typed)) {
            const ui::EngineLimitEdit edit = ui::engine_limit_edit(*r.value, std::llround(typed.on(shown)), r.stock, r.ceiling, r.unit);
            if (!edit.refusal.empty()) refuse_field(edit.refusal);
            changed = changed || edit.value != *r.value;
            *r.value = edit.value;
        }
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", r.tip));
        ImGui::SameLine();
        dim_text(ui::engine_limit_status(*r.value, r.stock, r.unit).c_str());
    }
    if (changed) s.session().set_engine_limits(limits);
}

void draw_inherited(Shell& s) {
    ui::InheritedPanelState& state = rules_ui().inherited;
    const std::vector<kits::Kit>& kits = ui::installed_kits();
    const ui::InheritedList& list = state.list(s.controller, kits);
    kit::SubHeading(ui::shown_text(ui::inherited_heading(list).c_str()));
    const bool kits_readable = list.unresolved_kits.empty();
    for (const ui::InheritedSoundCount& c : list.sounds) {
        ImGui::PushID(static_cast<int>(c.which));
        kit::TextWrapped(kit::format("%s", ui::sound_sentence(c).c_str()));
        if (c.inherited != 0) {
            kit::BeginDisabled(!kits_readable, "why.level.kits_unreadable");
            if (kit::Button("Remove")) state.remember(s.controller.remove_inherited_sound(c.which, kits), s.controller);
            kit::EndDisabled();
            if (!kits_readable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                kit::SetTooltip("Remove needs the kit files this level's parts came from, and some could not be read. "
                                  "Check that the kits folder in the editor's data folder is complete.");
            }
        }
        ImGui::PopID();
    }
    kit::TextWrapped(kit::format("%s", ui::volumes_sentence(list).c_str()));
    if (list.sound_volumes.value_or(0) != 0) {
        if (kit::Button("Remove##volumes")) state.remember(s.controller.remove_sound_volumes(), s.controller);
    }
    if (const std::string why = ui::unresolved_kits_sentence(list); !why.empty()) dim_text(why.c_str());
    dim_text("Remove takes them out of this map; Undo puts them back.");
    if (const std::string& refusal = state.refusal(s.controller); !refusal.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped(kit::format("%s", refusal.c_str()));
        ImGui::PopStyleColor();
    }
    dim_text(ui::navigation_sentence(list).c_str());
    dim_text(ui::object_settings_sentence(list).c_str());
}

}  // namespace echo::shell
