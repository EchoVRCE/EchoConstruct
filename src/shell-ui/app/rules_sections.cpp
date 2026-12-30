#include <algorithm>
#include <ui/map_templates.hpp>
#include <array>
#include <cctype>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <ui/shell_layout.hpp>
#include <echo/distribution/identities.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/script_instances.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/validate.hpp>
#include <ui/mesh_source.hpp>

#include "commands.hpp"
#include "gamemode_page.hpp"
#include "editors/script_component_editor.hpp"
#include "level_rules_shared.hpp"
#include "level_sections.hpp"
#include "panels.hpp"
#include "rules_field_row.hpp"
#include "rules_sections.hpp"
#include "viewport_tools.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

namespace gp = model::gameplay;
using namespace level_rules;

namespace {

using ui::gamemode::IdentityTable;
using ui::gamemode::identity_table;

bool is_ai_identity(const dist::Identity& identity) {
    return identity.variant == "ai" || identity.variant.ends_with("_ai");
}

// Bots path on the level's SVO flight navmesh, which the editor cannot rebuild: no combat map ships one, and an arena
// map's stops matching once the layout changes. The layout is re-read only after an open, edit, undo or redo (it
// decodes the scene).
bool bots_lack_navigation(Shell& s, const dist::Identity& identity) {
    if (identity.family == "combat") return true;
    if (identity.family != "arena") return false;
    const auto& files = s.session().carried().files;
    if (std::ranges::none_of(files, [](const model::CarriedFile& f) { return f.type_name == "CSVOResourceWin10"; })) return true;
    RulesUi& ui = rules_ui();
    const ui::EditorController::Counters& counters = s.controller.counters();
    if (ui.nav_revision != s.doc_revision || ui.nav_deltas != counters.deltas || ui.nav_resets != counters.resets) {
        ui.nav_revision = s.doc_revision;
        ui.nav_deltas = counters.deltas;
        ui.nav_resets = counters.resets;
        const model::Document& doc = s.session().document();
        const std::optional<model::ImportPoses> poses = codecs::import_pose_map(doc);
        const model::LayoutDelta delta = poses ? model::layout_delta(doc, *poses) : model::LayoutDelta{};
        ui.layout_changed = !delta.moved.empty() || !delta.added.empty() || delta.deleted != 0;
    }
    return ui.layout_changed;
}

void select_actors(Shell& s, std::span<const ActorId> ids) {
    if (ids.empty()) return;
    s.controller.select(ids, ui::SelectMode::Replace);
    frame_selection(s);
}

// G3b: the level's stock rules files, read again only when the level, the corpus or the balance list changes; each
// file's rows are rebuilt only when the rule edits change.
struct RulesStock {
    std::string                   key;
    std::vector<u64>              listed;
    std::size_t                   publishes{~std::size_t{0}};
    std::optional<ui::StockRules> stock;
    std::string                   error;
    struct Rows {
        bool                     built{};
        model::rules::Edits      edits;   // the edits `rows` were made with
        std::vector<ui::RuleRow> rows;
        std::vector<Diagnostic>  problems;
        bool                     unreadable{};
    };
    Rows files[2];
};

RulesStock& rules_stock(const ui::EditorController& c) {
    static RulesStock cache;
    const std::string& level = c.session().settings().level_name;
    const std::string  key = level + "|" + echo::path_utf8(c.session().corpus());
    const std::size_t  publishes = c.counters().publishes;
    if (cache.key == key && cache.publishes == publishes) return cache;
    cache.publishes = publishes;
    std::vector<u64> listed = ui::read_balance_list(c.session().document());
    if (cache.key == key && listed == cache.listed) return cache;
    cache = {};
    cache.key = key;
    cache.publishes = publishes;
    cache.listed = std::move(listed);
    Result<ui::StockRules> read = ui::stock_rules(cache.listed, c.session().corpus(), level);
    if (read.has_value()) {
        cache.stock = std::move(read.value());
    } else if (!read.diagnostics().empty()) {
        cache.error = read.diagnostics().front().message;
    }
    return cache;
}

const RulesStock::Rows* rules_rows(const ui::EditorController& c, RulesStock& cache, model::rules::File file) {
    const ui::StockRulesFile* stock = cache.stock ? cache.stock->file(file) : nullptr;
    if (stock == nullptr) return nullptr;
    RulesStock::Rows& rows = cache.files[static_cast<int>(file)];
    const model::rules::Edits& edits = c.session().rule_edits();
    if (rows.built && rows.edits == edits) return &rows;
    rows = {};
    rows.built = true;
    rows.edits = edits;
    Result<std::vector<ui::RuleRow>> made = ui::rule_rows(*stock, edits);
    Result<std::string>              body = ui::effective_body(*stock, edits);
    if (!made.has_value() || !body.has_value()) {
        rows.unreadable = true;
        return &rows;
    }
    rows.rows = std::move(made.value());
    rows.problems = model::rules::validate(file, body.value());
    return &rows;
}

void hover_tip(std::string_view text) {
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
}

// Empty `value`: back to the game's own. The first changed rule also makes the mode Modified, in the same undo step: a
// Stock mode ships no rule edits.
void set_own_rule(ui::EditorController& c, const ui::StockRulesFile& stock, const std::string& path, std::optional<double> value, bool private_too) {
    namespace rules = model::rules;
    const Result<std::vector<rules::Value>> known = rules::known_values(stock.file, stock.resource.body);
    if (!known.has_value()) return;
    const auto stock_value = [&](std::string_view p) { return std::ranges::find(known.value(), p, &rules::Value::path); };
    const auto none = known.value().end();
    const auto own = stock_value(path);
    if (own == none) return;
    const double number = value.value_or(own->number);
    const auto   twin = private_too ? stock_value(path + "_private") : none;
    model::mode::ModeSpec spec = c.session().mode_spec();
    if ((spec.kind != model::mode::ModeKind::Stock && twin == none) || !rules::check_value(*own->field, path, number).empty()) {
        (void)c.set_rule(stock, path, number);   // it says why it refuses
        return;
    }
    rules::Edits edits = c.session().rule_edits();
    for (const auto& rule : {own, twin}) {
        if (rule == none) continue;
        const rules::EditKey key{stock.file, rule->path};
        if (!value || *value == rule->number) edits.erase(key);
        else edits[key] = rules::format_literal(*rule->field, *value, rule->literal);
    }
    if (edits == c.session().rule_edits()) return;
    if (spec.kind == model::mode::ModeKind::Stock) {
        spec.kind = model::mode::ModeKind::Modified;
        ui::gamemode::heal_mode_identity(spec, c.session().settings().level_name);   // the game's own mode has no name; a changed one needs one
    }
    (void)c.set_mode(std::move(spec), std::move(edits), "Change " + std::string(own->field->label));
}

bool draw_rule(ui::EditorController& c, const ui::StockRulesFile& stock, const ui::RuleRow& row, float label_w, bool private_too = false) {
    namespace rules = model::rules;
    const rules::Field& field = *row.field;
    ImGui::PushID(row.path.c_str());
    row_label(row.label.c_str(), label_w);
    hover_tip(field.tooltip);
    bool committed = false;
    const auto commit = [&](std::optional<double> value) {
        set_own_rule(c, stock, row.path, value, private_too);
        committed = true;
    };
    const bool zero_or_one = field.kind == rules::Kind::Int && field.min == 0 && field.max == 1;
    if (field.kind == rules::Kind::Bool || zero_or_one) {
        bool on = row.number != 0;
        if (kit::Checkbox(kit::label("##value"), &on)) commit(on ? 1 : 0);
        hover_tip(field.tooltip);
    } else {
        const bool off = field.untimed != 0 && row.number == field.untimed;
        if (field.untimed != 0) {
            const double game = row.stock.value_or(field.untimed);
            bool         ticked = off;
            if (kit::Checkbox(kit::label("Off"), &ticked)) commit(ticked ? field.untimed : game != field.untimed ? game : 600);
            hover_tip(field.tooltip);
        }
        if (off && row.path == "round_timers|start" && ui::clock_decides(c)) {
            ImGui::SameLine();
            kit::TextColored(to_vec4(tok::warn), kit::format("ends after %.0f minutes", row.number / 60));
            hover_tip("Nobody can win before the clock runs out, because kills are counted when the time is up.");
        }
        if (!off) {
            if (field.untimed != 0) ImGui::SameLine();
            NumberSpec spec{.decimals = field.kind == rules::Kind::Int ? 0 : 2};
            if (field.min < field.max) spec.min = field.min, spec.max = field.max;
            NumberEdit edit;
            ImGui::SetNextItemWidth(px(field.untimed != 0 ? 70.0f : 110.0f));
            if (number_field(kit::label("##value"), row.number, spec, edit)) commit(edit.on(row.number));
            hover_tip(field.tooltip);
        }
    }
    if (row.edited && row.stock) {
        ImGui::SameLine();
        if (kit::Button(ICON_LC_ROTATE_CCW, kit::Kind::Secondary, kit::Size::Sm)) commit(std::nullopt);
        char tip[96];
        std::snprintf(tip, sizeof tip, "Back to the game's value (%g).", *row.stock);
        hover_tip(tip);
    }
    ImGui::PopID();
    return committed;
}

}  // namespace

void draw_custom_gametype(Shell& s, RulesUi&, std::span<const dist::Identity> known, float label_w) {
    row_label("Own game type", label_w);
    std::string typed = s.session().gametype();
    ImGui::SetNextItemWidth(-1);
    if (text_field(kit::label("##rules_custom"), typed, "echo_arena_private")) {
        if (typed.empty() || dist::classify_gametype(known, typed) != dist::GametypeClass::Invalid) s.session().set_gametype(typed);
        else refuse_field(ui_text("level_rules.custom_invalid"));
        typed = s.session().gametype();
    }
    const dist::GametypeClass kind = dist::classify_gametype(known, typed);
    item_tooltip("level_rules.custom");
    if (typed.empty()) return;
    switch (kind) {
        case dist::GametypeClass::Known:
            kit::TextColored(to_vec4(tok::ok), kit::format("%s %s", ui_text("level_rules.custom_known"),
                               dist::find_identity(known, typed)->label.c_str()));
            break;
        case dist::GametypeClass::Novel:
        case dist::GametypeClass::Invalid:
            ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(kind == dist::GametypeClass::Novel ? tok::warn : tok::error));
            kit::TextWrapped(kit::format("%s", ui_text(kind == dist::GametypeClass::Novel ? "level_rules.custom_novel" : "level_rules.custom_invalid")));
            ImGui::PopStyleColor();
            break;
    }
}

void draw_variant(Shell& s, const gp::Preset& active, const std::string& gametype, float label_w) {
    RulesUi&             ui = rules_ui();
    const IdentityTable& table = identity_table();
    const dist::Identity* current = dist::find_identity(table.rows, gametype);
    row_label("Variant", label_w);
    ImGui::SetNextItemWidth(-1);
    const std::string preview = current != nullptr ? current->label : "Custom: " + gametype;
    if (kit::BeginCombo(kit::label("##rules_variant"), kit::opt_text(preview.c_str()))) {
        for (const dist::Identity& identity : table.rows) {
            if (identity.family != active.key) continue;
            if (kit::Selectable(kit::label(identity.label.c_str()), current == &identity)) {
                s.session().set_gametype(identity.gametype == active.gametype ? std::string() : identity.gametype);
                ui.custom_open = false;
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("The game calls it %s", identity.gametype.c_str()));
        }
        ImGui::Separator();
        if (kit::Selectable(kit::label("Own game type..."), ui.custom_open || current == nullptr)) ui.custom_open = true;
        ImGui::EndCombo();
    }
    item_tooltip("level_rules.variant");
    if (!table.error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped(kit::format("%s", table.error.c_str()));
        ImGui::PopStyleColor();
    }
    if (current != nullptr && is_ai_identity(*current) && bots_lack_navigation(s, *current)) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped("Bots need navigation the editor can't rebuild yet: on this map they will not move correctly.");
        ImGui::PopStyleColor();
    }
    if (ui.custom_open || current == nullptr) draw_custom_gametype(s, ui, table.rows, label_w);
}

void draw_mode(Shell& s, float label_w, bool with_variant) {
    const gp::Preset& active = rules_preset(s);
    const bool        chosen = !s.session().rules_preset().empty();
    row_label("Game mode", label_w);
    ImGui::SetNextItemWidth(-1);
    if (kit::BeginCombo(kit::label("##rules_mode"), kit::opt_text(active.label.data()))) {
        for (const gp::Preset& p : gp::presets()) {
            if (kit::Selectable(kit::label(p.label.data()), chosen && p.mode == active.mode)) {
                s.controller.set_level_mode(p.key);
                if (!s.session().settings().parent_level_name) s.controller.set_parent_level(p.parent);
            }
        }
        ImGui::EndCombo();
    }
    item_tooltip("level_rules.mode");
    dim_text(active.summary.data());
    if (!chosen) dim_text(ui_text("level_rules.mode_inferred"));
    if (with_variant) draw_variant(s, active, rules_gametype(s), label_w);
}

// One row per team: the count, and a button that adds the next spawn of that team.
void draw_spawns(Shell& s, const gp::Gameplay& pieces) {
    kit::SubHeading("Spawn points");
    item_tooltip("level_rules.spawns");
    constexpr std::array kTeams{std::pair{gp::Team::Blue, Command::AddSpawnBlue},
                                std::pair{gp::Team::Orange, Command::AddSpawnOrange},
                                std::pair{gp::Team::Spectator, Command::AddSpawnSpectator},
                                std::pair{gp::Team::Social, Command::AddSpawnSocial}};
    if (!ImGui::BeginTable("##spawns", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) return;
    kit::TableSetupColumn(kit::label("team"), ImGuiTableColumnFlags_WidthStretch);
    kit::TableSetupColumn(kit::label("count"), ImGuiTableColumnFlags_WidthFixed, px(24));
    kit::TableSetupColumn(kit::label("select"), ImGuiTableColumnFlags_WidthFixed, kit::ButtonWidth("Select", kit::Kind::Tertiary, kit::Size::Sm));
    kit::TableSetupColumn(kit::label("add"), ImGuiTableColumnFlags_WidthFixed, px(64));
    for (const auto& [team, command] : kTeams) {
        ImGui::PushID(static_cast<int>(team));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        // Combat levels keep the spawns both teams share in the spectators' slots.
        const bool shared = team == gp::Team::Spectator && rules_preset(s).mode == gp::Mode::Combat;
        kit::TextUnformatted(shared ? "Both teams" : kit::text(gp::team_name(team).data()));
        ImGui::TableNextColumn();
        kit::Text(kit::format("%zu", pieces.count(team)));
        ImGui::TableNextColumn();
        if (pieces.count(team) > 0 && kit::Button("Select", kit::Kind::Tertiary, kit::Size::Sm, "level_rules.select_spawns")) {
            std::vector<ActorId> spawns;
            for (const gp::Spawn& spawn : pieces.spawns) {
                if (spawn.kind == gp::SpawnKind::Team && spawn.team == team) spawns.push_back(spawn.actor);
            }
            select_actors(s, spawns);
        }
        ImGui::TableNextColumn();
        const bool room = gp::next_free_slot(pieces, team).has_value();
        kit::BeginDisabled(!room, "why.rules.full");
        if (kit::Button(ICON_LC_PLUS " Add", kit::Kind::Secondary, kit::Size::Sm)) run_command(s, command);
        kit::EndDisabled();
        if (room) item_tooltip(command_info(command).text_key);
        else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip("Every spawn slot this team has is taken. Delete one of its spawn points to add another here.");
        ImGui::PopID();
    }
    const std::size_t primary = pieces.count(gp::SpawnKind::Primary);
    const std::size_t kept = pieces.count(gp::SpawnKind::Protected) + pieces.count(gp::SpawnKind::Other);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    kit::TextColored(to_vec4(tok::text_dim), "Any team");
    ImGui::TableNextColumn();
    kit::Text(kit::format("%zu", primary));
    if (kept > 0) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        kit::TextColored(to_vec4(tok::text_dim), "Original level");
        ImGui::TableNextColumn();
        kit::Text(kit::format("%zu", kept));
    }
    ImGui::EndTable();
}

void draw_pieces(Shell& s, const gp::Gameplay& pieces, gp::Mode mode) {
    kit::SubHeading("Goals and disc");
    item_tooltip("level_rules.pieces");
    for (gp::Team team : {gp::Team::Blue, gp::Team::Orange}) {
        std::vector<ActorId> goals;
        for (const gp::Goal& g : pieces.goals) {
            if (g.team == team) goals.push_back(g.actor);
        }
        const std::string label = std::string(gp::team_name(team)) + " goal: " + (goals.empty() ? "none" : std::to_string(goals.size()));
        if (kit::Selectable(kit::gated_label(label.c_str()), false, kit::EnabledIf{!goals.empty(), "why.list.none_to_select"})) select_actors(s, goals);
    }
    std::vector<ActorId> discs;
    for (const gp::Disc& d : pieces.discs) discs.push_back(d.actor);
    const std::string disc_label = "Disc: " + (discs.empty() ? std::string("none") : std::to_string(discs.size()));
    if (kit::Selectable(kit::label(disc_label.c_str()), false, kit::EnabledIf{!discs.empty(), "why.list.none_to_select"})) select_actors(s, discs);

    const std::vector<std::string> missing = gp::missing_for(mode, pieces);
    if (missing.empty()) return;
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
    for (const std::string& line : missing) kit::TextWrapped(kit::format(ICON_LC_TRIANGLE_ALERT "  %s", line.c_str()));
    ImGui::PopStyleColor();
}

void draw_rules_file(Shell& s, const ui::StockRulesFile& stock) {
    RulesStock&             cache = rules_stock(s.controller);
    const RulesStock::Rows* rows = rules_rows(s.controller, cache, stock.file);
    const float             label_w = px(190);
    if (rows == nullptr || rows->unreadable) {
        kit::TextColored(to_vec4(tok::error), kit::format(ICON_LC_CIRCLE_ALERT "  %s's rules could not be read.", stock.name.c_str()));
        return;
    }
    std::string_view group;
    bool shown = true;
    for (const ui::RuleRow& row : rows->rows) {
        if (row.field->group != group) {
            if (group == "Respawn" && shown) ImGui::TreePop();
            group = row.field->group;
            if (group == "Respawn") {
                shown = kit::TreeNode(kit::label("Respawn delays"));
                hover_tip("Seconds a player waits to respawn, per spawn group, objective and role.");
            } else {
                shown = true;
                kit::TextColored(to_vec4(tok::text_dim), kit::format("%.*s", static_cast<int>(group.size()), group.data()));
            }
        }
        if (shown) draw_rule(s.controller, stock, row, label_w);
    }
    if (group == "Respawn" && shown) ImGui::TreePop();

    if (rows->problems.empty()) return;
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::error));
    for (const Diagnostic& d : rows->problems) kit::TextWrapped(kit::format(ICON_LC_CIRCLE_ALERT "  %s", d.message.c_str()));
    ImGui::PopStyleColor();
    dim_text("Export and Play stay blocked until these are fixed.");
}

void draw_rules(Shell& s, gp::Mode mode) {
    if (mode == gp::Mode::Social) {
        dim_text("Social: no score and no timer.");
        return;
    }
    RulesStock& cache = rules_stock(s.controller);
    if (!cache.error.empty()) {
        kit::TextColored(to_vec4(tok::warn), kit::format(ICON_LC_TRIANGLE_ALERT "  %s", cache.error.c_str()));
        return;
    }
    const bool combat = mode == gp::Mode::Combat;
    const ui::StockRulesFile* stock =
        cache.stock ? cache.stock->file(combat ? model::rules::File::MapSettings : model::rules::File::ArenaRules) : nullptr;
    if (stock == nullptr) {
        dim_text(combat ? "This level loads no combat settings file, so the combat rules scripts use their defaults."
                        : "This level does not load the arena rules file, so there are no arena rules to change.");
        return;
    }
    const std::string& named = s.session().map_name();
    if (combat) {
        const std::string  name = (named.empty() ? s.session().settings().level_name : named) + "_map_settings";
        dim_text(("These values ship in the map's own settings file, " + name + ". The game's maps keep theirs.").c_str());
    } else {
        const std::string  name = (named.empty() ? s.session().settings().level_name : named) + "_arena_rules";
        dim_text(("Changed values ship in the map's own arena rules file, " + name +
                  ", which the game reads in place of the shared arena rules only while this map is loaded. Stock arenas "
                  "keep theirs.").c_str());
    }
    draw_rules_file(s, *stock);
}

namespace {

struct BodyView {
    const ui::EditorController*    controller{};
    u64                            generation{~u64{0}}, revision{~u64{0}};
    ui::BodySummary                summary;
    std::vector<ui::BodyCountRow>  rows;
    std::vector<ActorId>           dressed;
    std::optional<std::vector<ui::SkeletonView>> skeletons;   // read when their list is first opened
};

// Rebuilt once per edit: it walks every object and reads the level's customization files.
BodyView& body_view(Shell& s) {
    static BodyView view;
    if (view.controller == &s.controller && view.generation == s.controller.document_generation() && view.revision == s.controller.content_revision()) return view;
    view = {};
    view.controller = &s.controller;
    view.generation = s.controller.document_generation();
    view.revision = s.controller.content_revision();
    view.summary = ui::body_summary(s.session().document(), s.session().carried());
    view.rows = ui::body_count_rows(view.summary);
    const ui::CosmeticDisplays displays = ui::read_cosmetic_displays(s.session().carried(), s.session().corpus());
    std::vector<u64>           dressed;
    for (const codecs::CustomizationRow& row : displays.customization) dressed.push_back(row.head.actornodeid);
    std::ranges::sort(dressed);
    for (const model::Actor& actor : s.session().document().actors)
        if (std::ranges::binary_search(dressed, static_cast<u64>(actor.nodeid))) view.dressed.push_back(actor.id);
    return view;
}

}  // namespace

// F16 C6: what swaps the player's body here. The same rows the agent's `bodies` read returns.
void draw_bodies(Shell& s) {
    BodyView& view = body_view(s);
    kit::SubHeading("Bodies");
    dim_text("A body zone gives a player the arena or combat body when they enter; a launch tube gives them the arena one. "
             "Click a row to select and show them.");
    for (const ui::BodyCountRow& row : view.rows) {
        const std::string label = std::string(row.label) + ": " + (row.actors.empty() ? std::string("none") : std::to_string(row.actors.size())) +
                                  "##bodies_" + std::string(row.key);
        if (kit::Selectable(kit::gated_label(label.c_str()), false, kit::EnabledIf{!row.actors.empty(), "why.list.none_to_select"})) select_actors(s, row.actors);
    }
    if (kit::Button(ICON_LC_PLUS " Add combat body zones", kit::Kind::Secondary, kit::Size::Sm)) {
        report_status(s, s.controller.add_kit("combat_chassis_zones", Trs{}, persist::KitFill::All));
        redraw_viewport(s);
    }
    hover_tip("Adds the combat lobby's two landing zones in the middle of the map. Move or resize them like any zone.");
    dim_text("Body rules: Stat modifiers are set by scripts: add a Stat modifier starter (New script from starter). "
             "Weapons are tuned on each weapon's card; a body's look comes from catalog items.");
    if (kit::TreeNode(kit::label("Skeletons (read only)##bodies_skeletons"))) {
        if (!view.skeletons) view.skeletons = ui::level_skeletons(s.session().carried(), s.session().corpus(), s.session().names());
        const std::vector<ui::SkeletonView>& skeletons = *view.skeletons;
        if (skeletons.empty()) dim_text("The level's load list gives no model a skeleton.");
        for (const ui::SkeletonView& v : skeletons) {
            const std::string label = v.name + ": " + (v.why.empty() ? std::to_string(v.joints.size()) + " joints" : std::string("unreadable")) +
                                      "##skeleton_" + std::to_string(v.model);
            if (!kit::TreeNode(kit::gated_label(label.c_str()))) continue;
            dim_text((v.why.empty() ? v.bind_pose : v.why).c_str());
            for (std::size_t i = 0; i < v.joints.size(); ++i) {
                const std::string parent = v.joints[i].parent < 0 ? std::string(" (root)") : " < " + std::to_string(v.joints[i].parent);
                kit::BulletText(kit::format("%zu %s%s", i, v.joints[i].name.c_str(), parent.c_str()));
            }
            ImGui::TreePop();
        }
        dim_text("Bone data stays fixed: imported rigged cosmetics bind to these joints.");
        ImGui::TreePop();
    }
    const std::string cards = "Customization cards: " + std::to_string(view.dressed.size()) + "##bodies_customization";
    if (kit::Selectable(kit::label(cards.c_str()), false, kit::EnabledIf{!view.dressed.empty(), "why.list.none_to_select"})) select_actors(s, view.dressed);
    hover_tip("The objects that set the players' body, bracers and boosters. "
              "Click to select them; their settings are in Details.");
    for (const ui::CarriedBodyKind* kind : view.summary.carried) {
        kit::TextUnformatted(kit::text(kind->title.data(), kind->title.data() + kind->title.size()));
        dim_text(std::string(kind->about).c_str());
    }
}

void draw_mode_issues(const std::vector<Diagnostic>& issues) {
    for (const Diagnostic& d : issues) {
        const ImVec4 colour = to_vec4(d.severity == Severity::Blocking ? tok::error : d.severity == Severity::Warning ? tok::warn : tok::text_dim);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        kit::TextWrapped(kit::format("%s", d.message.c_str()));
        ImGui::PopStyleColor();
        hover_tip(d.code);
    }
}

void draw_mode_settings(model::mode::ModeSpec& spec) {
    namespace md = model::mode;
    kit::SubHeading("Mode settings");
    dim_text("Each setting is an open variable of the rules script; its value here is the one this map gives it.");
    int remove = -1;
    if (!spec.settings.empty() && ImGui::BeginTable("##mode_settings", 6, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        kit::TableSetupColumn(kit::label("Label"));
        kit::TableSetupColumn(kit::label("Variable"));
        kit::TableSetupColumn(kit::label("Type"));
        kit::TableSetupColumn(kit::label("Value"));
        kit::TableSetupColumn(kit::label("Range"));
        kit::TableSetupColumn(kit::label(""), ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < spec.settings.size(); ++i) {
            md::ModeSetting& setting = spec.settings[i];
            ImGui::PushID(static_cast<int>(i));
            const auto text_cell = [](const char* id, const char* hint, std::string& value) {
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                text_field(kit::label(id), value, kit::opt_text(hint));
            };
            text_cell("##label", "Round length", setting.label);
            text_cell("##key", "round_seconds", setting.key);
            ImGui::TableNextColumn();
            static const ui::UserText kKinds[] = {"Integer", "Number", "On/off"};
            int kind = setting.kind == model::rules::Kind::Int ? 0 : setting.kind == model::rules::Kind::Real ? 1 : 2;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (kit::Combo(kit::label("##kind"), &kind, kKinds)) {
                setting.kind = kind == 0 ? model::rules::Kind::Int : kind == 1 ? model::rules::Kind::Real : model::rules::Kind::Bool;
                if (setting.kind == model::rules::Kind::Bool) setting.default_literal = "false", setting.value_literal.clear();
            }
            text_cell("##value", setting.default_literal.empty() ? "default" : setting.default_literal.c_str(), setting.value_literal);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            kit::BeginDisabled(setting.kind == model::rules::Kind::Bool, "why.rules.bool_range");
            NumberEdit edit;
            if (number_field(kit::label("##min"), setting.min, {}, edit)) setting.min = edit.on(setting.min);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (number_field(kit::label("##max"), setting.max, {}, edit)) setting.max = edit.on(setting.max);
            kit::EndDisabled();
            hover_tip("Lowest and highest value. Equal values mean any value.");
            ImGui::TableNextColumn();
            if (kit::Button("Remove", kit::Kind::Secondary, kit::Size::Sm)) remove = static_cast<int>(i);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (remove >= 0) spec.settings.erase(spec.settings.begin() + remove);
    if (kit::Button("Add setting")) {
        const std::string key = "setting_" + std::to_string(spec.settings.size() + 1);
        spec.settings.push_back({key, "Setting " + std::to_string(spec.settings.size() + 1), model::rules::Kind::Real, "0", "", 0, 0});
    }
}

void draw_rules_graph_picker(Shell& s, model::mode::ModeSpec& spec, bool on_level) {
    std::string preview = "Choose the script that runs your mode";
    if (spec.rules_graph != 0) preview = ui::script_level_title(s.controller, spec.rules_graph) + (on_level ? "" : " (not on this level)");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label("##rules_graph"), kit::opt_text(preview.c_str()))) {
        std::vector<std::pair<std::string, u64>> entries;
        for (const u64 asset : script::script_assets_in(s.session().document())) entries.emplace_back(ui::script_level_title(s.controller, asset), asset);
        const auto is_rules = [](const std::string& title) {
            std::string lower(title);
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return lower.find("rules") != std::string::npos;
        };
        std::stable_partition(entries.begin(), entries.end(), [&](const auto& e) { return is_rules(e.first); });
        if (entries.empty()) kit::TextDisabled("No scripts on this level yet. Add your rules script to an object, then pick it here.");
        for (const auto& [title, asset] : entries) {
            ImGui::PushID(title.c_str());
            if (kit::Selectable(kit::label(title.c_str()), asset == spec.rules_graph)) spec.rules_graph = asset;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    hover_tip("The script that runs your mode. Your mode settings below are written onto it.");
}

model::mode::ModeKind draw_mode_kind(Shell& s, float label_w, bool with_summary) {
    namespace md = model::mode;
    md::ModeSpec      spec = s.session().mode_spec();
    const std::size_t overrides = s.session().rule_edits().size();
    if (!s.session().rules_preset().empty()) spec.family = s.session().rules_preset();
    spec.rules = s.session().rule_edits();

    row_label("Rules", label_w);
    for (const md::ModeKind k : {md::ModeKind::Stock, md::ModeKind::Modified, md::ModeKind::Custom}) {
        if (k != md::ModeKind::Stock) ImGui::SameLine();
        const bool locked = overrides > 0 && k != md::ModeKind::Modified;
        kit::BeginDisabled(locked, "why.object.locked");
        if (kit::RadioButton(ui::shown_text(md::kind_label(k).data()), spec.kind == k)) spec.kind = k;
        kit::EndDisabled();
        if (locked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::SetTooltip(kit::format("This map overrides %zu stock setting(s). Reset them under Score and time first.", overrides));
        } else if (k == md::ModeKind::Stock) {
            hover_tip("The stock rules, unchanged.");
        } else if (k == md::ModeKind::Modified) {
            hover_tip("The stock rules with some settings changed for this map only (round length, score to win, ...).");
        } else {
            hover_tip("Your own mode: the stock rules scripts are off and your rules script runs the match, fed by your settings.");
        }
    }
    if (overrides > 0) spec.kind = md::ModeKind::Modified;

    if (spec.kind != md::ModeKind::Stock) {
        row_label("Mode name", label_w);
        ImGui::SetNextItemWidth(-FLT_MIN);
        text_field(kit::label("##mode_name"), spec.name, "capture_the_disc");
    }

    const std::vector<std::string>& submodes = ui::combat_submode_keys();
    if (spec.family == "combat") {
        row_label("Combat mode", label_w);
        constexpr const char* kOwn = "The map's own (from its kits)";
        const std::string preview = spec.combat_mode.empty() ? kOwn : md::submode_label(spec.combat_mode);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (kit::BeginCombo(kit::label("##combat_mode"), kit::opt_text(preview.c_str()))) {
            if (kit::Selectable(kit::label(kOwn), spec.combat_mode.empty())) spec.combat_mode.clear();
            for (const std::string& key : submodes) {
                if (kit::Selectable(kit::label(md::submode_label(key).c_str()), spec.combat_mode == key)) spec.combat_mode = key;
            }
            ImGui::EndCombo();
        }
    }

    bool has_graph = false;
    if (spec.kind == md::ModeKind::Custom) {
        row_label("Rules script", label_w);
        has_graph = spec.rules_graph != 0 && !script::script_instances_of(s.session().document(), spec.rules_graph).empty();
        const u64 picked = spec.rules_graph;
        draw_rules_graph_picker(s, spec, has_graph);
        if (spec.rules_graph != picked) has_graph = !script::script_instances_of(s.session().document(), spec.rules_graph).empty();
        draw_mode_settings(spec);
    }

    std::vector<Diagnostic> issues = model::mode::mode_issues(spec, {has_graph, s.controller.validation().mode_evidence().rows, submodes, echo::ui::gamemode::ingame_checked()});
    if (has_graph) {
        const std::vector<Diagnostic> unwritten = s.controller.sync_mode_settings(false);
        issues.insert(issues.end(), unwritten.begin(), unwritten.end());
    }
    draw_mode_issues(issues);
    // The preset and the rule edits stay the truth for family and overrides; the stored spec keeps its own.
    spec.family = s.session().mode_spec().family;
    spec.rules = s.session().mode_spec().rules;
    static bool settings_pending = false;
    const md::ModeSpec& stored = s.session().mode_spec();
    if (spec.kind != stored.kind || spec.rules_graph != stored.rules_graph || spec.settings != stored.settings) settings_pending = true;
    if (spec != stored) s.controller.set_mode(std::move(spec), std::nullopt, "Edit mode", true);
    if (!ImGui::IsAnyItemActive()) s.controller.seal_mode_step();
    if (with_summary) draw_gamemode_summary(s);
    // Written once the edit settles, so typing a value is one undo step rather than one per keystroke.
    if (settings_pending && !ImGui::IsAnyItemActive()) {
        s.controller.sync_mode_settings(true);
        settings_pending = false;
    }
    return s.session().mode_spec().kind;
}

const gp::Gameplay& gameplay_pieces(Shell& s) {
    RulesUi& ui = rules_ui();
    if (const ui::ContentStamp now = s.controller.content_stamp(); ui.pieces_of != now) {
        ui.pieces = s.session().is_open() ? gp::read_gameplay(s.session().document()) : gp::Gameplay{};
        ui.pieces_of = now;
    }
    return ui.pieces;
}

std::string rules_gametype(Shell& s) { return echo::ui::gamemode::played_gametype(s.controller); }

const gp::Preset& rules_preset(Shell& s) { return s.controller.play_preset(); }

}  // namespace echo::shell

namespace echo::ui {

const StockRulesFile* level_rules_file(const EditorController& c, model::rules::File file) {
    const shell::RulesStock& cache = shell::rules_stock(c);
    return cache.stock ? cache.stock->file(file) : nullptr;
}

const std::vector<RuleRow>* level_rule_rows(const EditorController& c, model::rules::File file) {
    const shell::RulesStock::Rows* rows = shell::rules_rows(c, shell::rules_stock(c), file);
    return rows != nullptr && !rows->unreadable ? &rows->rows : nullptr;
}

bool clock_decides(const EditorController& c) {
    static ContentStamp of;
    static bool         decides = false;
    if (const ContentStamp now = c.content_stamp(); of != now) {
        of = now;
        decides = c.session().is_open() && clock_decides_round(c);
    }
    return decides;
}

bool rules_field_row(EditorController& c, const model::rules::Field& field, std::string_view concrete_path, bool private_too) {
    shell::RulesStock&             cache = shell::rules_stock(c);
    const ui::StockRulesFile*      stock = cache.stock ? cache.stock->file(field.file) : nullptr;
    const shell::RulesStock::Rows* rows = shell::rules_rows(c, cache, field.file);
    if (stock == nullptr || rows == nullptr) return false;
    const auto row = std::ranges::find(rows->rows, concrete_path, &RuleRow::path);
    if (row == rows->rows.end() || row->field != &field) return false;
    return shell::draw_rule(c, *stock, *row, shell::px(150), private_too);
}

}  // namespace echo::ui
