#include <ui/quest_pc_only.hpp>

#include <ui/map_builder.hpp>
#include <ui/object_names.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/zone_actions.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/quest/apply_overrides.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <unordered_set>

namespace echo::ui {
namespace {

using Kind = PcOnlyThing::Kind;
using model::rules::File;

constexpr std::string_view kFirstToN = "first_to_n";   // gamemodes.tsv
constexpr std::string_view kWhy = "the map was exported without scripts";

std::optional<int> target_score(const model::mode::ModeSpec& mode) {
    if (mode.preset != kFirstToN && mode.template_key != kFirstToN) return std::nullopt;
    const auto setting = std::ranges::find(mode.settings, "target_score", &model::mode::ModeSetting::key);
    if (setting == mode.settings.end()) return std::nullopt;
    const int points = std::atoi((setting->value_literal.empty() ? setting->default_literal : setting->value_literal).c_str());
    return points > 0 ? std::optional(points) : std::nullopt;
}

std::string mode_title(const model::mode::ModeSpec& mode) {
    if (const std::optional<int> points = target_score(mode)) return "First to " + std::to_string(*points);
    return friendly_label(!mode.preset.empty() ? mode.preset : mode.name);
}

std::vector<quest::NeededStep> steps_of(const script::AuthoredGraph& graph) {
    std::vector<quest::NeededStep> out;
    const script::NodeCatalog*     catalog = script_catalog();
    if (catalog == nullptr) return out;
    for (const script::GraphNode& node : graph.nodes) {
        const script::NodeTypeInfo* info = catalog->find(node.type);
        if (info == nullptr) continue;
        const auto type = catalog->schema().find(info->bind_class);
        if (type == catalog->schema().end() || type->second.unbound || type->second.ports.empty()) continue;
        out.push_back({type->second.typehash, friendly_label(node.type)});
    }
    return out;
}

std::string object_name(const model::Actor& actor) { return plain_object_name(persistence::shown_actor_name(actor.name)); }

// The events the graphs listen for that this map made itself: no script of the game knows them.
std::unordered_set<u64> own_events_heard(const PcOnlySource& map, const std::vector<PcOnlyThing>& scripts, const std::map<u64, std::string>& graph_of) {
    std::unordered_set<u64> out;
    if (map.events == nullptr) return out;
    for (const PcOnlyThing& script : scripts) {
        const auto graph = map.graphs->get(graph_of.at(script.asset));
        if (graph == nullptr) continue;
        for (const script::GraphNode& node : graph->nodes) {
            if (node.type != script::kOnEventType || !node.literals.contains("event")) continue;
            for (std::size_t k = 0; k < script::event_count(node); ++k) {
                const auto held = node.literals.find(script::listener_literal("event", k));
                if (held == node.literals.end()) continue;
                const script::EventRef* event = map.events->find(held->second.bits);
                if (event != nullptr && event->map_scoped) out.insert(held->second.bits);
            }
        }
    }
    return out;
}

void add_scripts_and_zones(const PcOnlySource& map, std::vector<PcOnlyThing>& out) {
    if (map.graphs == nullptr) return;
    std::map<u64, PcOnlyThing> scripts;
    std::map<u64, std::string> graph_of;
    for (const script::Attached& row : script::attached_scripts(map.doc, *map.graphs, map.map)) {
        if (!row.graph) continue;
        const bool   rules = row.asset == map.mode.rules_graph;
        PcOnlyThing& script = scripts[row.asset];
        script.kind = rules ? Kind::Rules : Kind::Script;
        script.name = rules ? mode_title(map.mode) : friendly_label(*row.graph);
        script.asset = row.asset;
        if (rules) script.lead = target_score(map.mode);
        if (const model::Actor* actor = model::find_actor(map.doc, row.actor)) script.nodeids.push_back(static_cast<u64>(actor->nodeid));
        graph_of.emplace(row.asset, *row.graph);
    }
    std::vector<PcOnlyThing> runs;   // these go into the Quest map
    for (auto& [asset, script] : scripts) {
        if (quest_ships_map_scripts()) {
            script.steps = steps_of(*map.graphs->get(graph_of.at(asset)));
            const quest::NeededStep* missing = map.game != nullptr ? quest::missing_step(script.steps, *map.game) : nullptr;
            if (map.game != nullptr && missing == nullptr) {
                runs.push_back(std::move(script));
                continue;
            }
            if (missing != nullptr) script.steps = {quest::NeededStep(*missing)};
        }
        out.push_back(std::move(script));
    }
    if (quest_ships_map_scripts() && map.game == nullptr) return;

    std::unordered_set<u64> heard = own_events_heard(map, out, graph_of);
    for (const u64 event : own_events_heard(map, runs, graph_of)) heard.erase(event);
    if (heard.empty()) return;
    std::unordered_set<u64> parents;
    for (const model::Actor& a : map.doc.actors)
        if (a.parent) parents.insert(static_cast<u64>(*a.parent));
    for (const model::Actor& a : map.doc.actors) {
        const std::vector<u64> sent = zones::zone_events(a);
        // A zone that is also something else, or carries other objects, stays: nobody hears it, and it does no harm.
        const bool only_a_zone = a.components.size() == 1 && !parents.contains(static_cast<u64>(a.id));
        if (sent.empty() || !only_a_zone || !std::ranges::all_of(sent, [&](u64 event) { return heard.contains(event); })) continue;
        out.push_back({Kind::Zone, object_name(a), static_cast<u64>(a.nodeid), {static_cast<u64>(a.nodeid)}, {}});
    }
}

bool is_button_edit(const model::CanvasFieldEdit& e) { return e.path == codecs::kButtonActionPath || e.path == codecs::kUniqueButtonPath; }

// Switching a button off changes a name in the Quest game's own script. Every other change needs a copy of the PC script.
bool stays_on_pc(const model::CanvasFieldEdit& e) {
    if (!is_button_edit(e)) return false;
    if (!quest_ships_map_scripts() || e.path != codecs::kButtonActionPath) return true;
    const Result<codecs::ButtonAction> action = codecs::decode_button_action(e.value);
    return !action.has_value() || action.value().kind != codecs::ButtonActionKind::Disable;
}

quest::ConversionEntry entry(const PcOnlyThing& thing, const std::string& level) {
    quest::ConversionEntry e;
    const bool edit = thing.kind == Kind::Values || thing.kind == Kind::Steps;
    e.step = edit ? quest::Step::Converted : quest::Step::Dropped;
    e.rule = edit ? "QS.F4.EDIT_PC_ONLY" : "QS.F4.SCRIPT_DROPPED";
    e.family = "F4";
    e.subject = level;
    e.type = script::kScriptResourceType;
    e.name = thing.asset;
    e.reason = !quest_ships_map_scripts()  ? std::string(kWhy)
               : thing.steps.empty() ? std::string("the script it is for was left out")
                                     : "the Quest game doesn't have the step '" + thing.steps.front().label + "'";
    e.severity = Severity::Warning;
    switch (thing.kind) {
        case Kind::Rules: e.original = "The rules '" + thing.name + "'"; break;
        case Kind::Script: e.original = "The script '" + thing.name + "'"; break;
        case Kind::Zone: e.original = "The trigger zone '" + thing.name + "'"; break;
        case Kind::Buttons: e.original = "What you changed about screen buttons"; break;
        case Kind::Values: e.original = thing.name; e.replacement = "your changed values"; break;
        case Kind::Steps: e.original = thing.name; e.replacement = "your changed steps"; break;
    }
    if (thing.kind == Kind::Zone) e.actor = thing.asset;
    if (thing.lead) e.reason += "; the match ends when a team leads by " + std::to_string(*thing.lead);
    return e;
}

}  // namespace

std::vector<PcOnlyThing> pc_only_things(const PcOnlySource& map) {
    std::vector<PcOnlyThing> out;
    std::set<u64>            values, steps;
    add_scripts_and_zones(map, out);
    if (!quest_ships_map_scripts()) {
        for (const model::ScriptConstEdit& e : map.doc.script_const_edits) values.insert(e.asset);
        for (const model::StockGraphEdits& e : map.doc.stock_graph_edits) steps.insert(e.asset);
    }
    for (const u64 asset : values) out.push_back({Kind::Values, script_display_name(asset), asset, {}, {}});
    for (const u64 asset : steps) out.push_back({Kind::Steps, script_display_name(asset), asset, {}, {}});
    if (std::ranges::any_of(map.doc.canvas_edits, stays_on_pc)) out.push_back({Kind::Buttons, {}, 0, {}, {}});
    return out;
}

std::string pc_only_sentence(const PcOnlyThing& thing) {
    const std::string named = "'" + thing.name + "'";
    if (!thing.steps.empty())
        return std::string(thing.kind == Kind::Rules ? "Your rules " : "Your script ") + named
               + " can't run on Quest: the Quest game doesn't have the step '{step}'. The Quest map leaves this out.";
    switch (thing.kind) {
        case Kind::Rules:
            if (thing.lead) {
                const std::string points = std::to_string(*thing.lead);
                return "Your rules " + named + " need Google's Android tools to run on Quest. Without the tools they become a lead of " + points + ": the match ends when a team is "
                     + points + " points ahead, or when the game's own match time is over. For that, the map must load in place of one of the game's levels.";
            }
            return "Your rules " + named + " need Google's Android tools to run on Quest. Without the tools the Quest map leaves them out.";
        case Kind::Script: return "Your script " + named + " needs Google's Android tools to run on Quest. Without the tools the Quest map leaves it out.";
        case Kind::Zone: return "Your trigger zone " + named + " is for a script. Without Google's Android tools nothing happens there on Quest.";
        case Kind::Values: return "The values you changed in the script " + named + " need Google's Android tools to go to Quest. Without the tools it runs there as the game made it.";
        case Kind::Steps: return "The steps you changed in the script " + named + " need Google's Android tools to go to Quest. Without the tools it runs there as the game made it.";
        case Kind::Buttons:
            if (quest_ships_map_scripts()) return "A new action for a screen button works on PC only for now. On Quest that button does nothing.";
            return "What you changed about screen buttons works on PC only for now. On Quest the game's buttons do what they always do.";
    }
    return {};
}

model::rules::Edits quest_rules_without_script(model::rules::Edits rules, const std::vector<PcOnlyThing>& things) {
    const auto mode = std::ranges::find(things, Kind::Rules, &PcOnlyThing::kind);
    if (mode == things.end()) return rules;
    // gamemodes.tsv writes "no limit" as 4000 seconds and a lead of 999, for a script to end the round.
    constexpr double kHour = 3600, kNoLead = 999;
    for (const char* path : {"round_rules|round_time", "round_rules|round_time_private"})
        if (const auto at = rules.find({File::ArenaRules, path}); at != rules.end() && std::atof(at->second.c_str()) >= kHour) rules.erase(at);
    for (const char* path : {"mercy_win_point_spread", "mercy_win_point_spread_private"}) {
        if (mode->lead) rules[{File::ArenaRules, path}] = std::to_string(*mode->lead);
        else if (const auto at = rules.find({File::ArenaRules, path}); at != rules.end() && std::atof(at->second.c_str()) >= kNoLead) rules.erase(at);
    }
    return rules;
}

bool is_combat_map(const model::Document& doc, std::string_view gametype, std::string_view level, std::string_view parent) {
    const auto combat_level = [](std::string_view name) { return name.starts_with("mpl_combat_") || name.starts_with("mpl_lobby_b_combat"); };
    return gametype.starts_with("echo_combat") || combat_level(level) || combat_level(parent) || quest::is_combat_map(script::script_assets(doc));
}

namespace {

Status leave_out(ExportSnapshot& copy, const std::vector<PcOnlyThing>& things, const std::string& level, std::string_view map, quest::ConversionReport& report) {
    std::vector<ActorId>           zones;
    std::unordered_set<u64>        scripts;
    for (const PcOnlyThing& thing : things) {
        if (Status added = report.add(entry(thing, level)); !added.ok()) return added;
        if (thing.kind == Kind::Rules || thing.kind == Kind::Script) scripts.insert(thing.asset);
        if (thing.kind != Kind::Zone) continue;
        if (const model::Actor* zone = model::find_actor_by_nodeid(copy.document, ActorNameHash{thing.asset})) zones.push_back(zone->id);
    }
    copy.rule_edits = quest_rules_without_script(std::move(copy.rule_edits), things);
    if (!scripts.empty()) {
        std::map<u64, std::vector<Symbol64>> rows;   // by actor
        for (const script::Attached& row : script::attached_scripts(copy.document, *copy.graphs, map))
            if (scripts.contains(row.asset)) rows[static_cast<u64>(row.actor)].push_back(row.instance);
        const CsNameHash system = codecs::system_of_type("CScriptCRWin10");
        for (model::Actor& actor : copy.document.actors) {
            const auto held = rows.find(static_cast<u64>(actor.id));
            if (held == rows.end()) continue;
            std::erase_if(actor.components, [&](const model::ComponentInstance& c) {
                return c.system == system && std::ranges::find(held->second, c.instance_name) != held->second.end();
            });
        }
        quest::close_row_slots(copy.document);
    }
    quest::remove_actors(copy.document, zones);
    return {};
}

}  // namespace

Status leave_out_unknown_steps(ExportSnapshot& copy, const std::string& level, std::string_view map, const quest::QuestExportContext& game,
                               quest::ConversionReport& report) {
    std::vector<PcOnlyThing> things = pc_only_things({copy.document, copy.graphs.get(), copy.events.get(), copy.mode, map, &game});
    std::erase_if(things, [](const PcOnlyThing& thing) { return thing.kind == Kind::Buttons; });   // build_quest_copy's
    return leave_out(copy, things, level, map, report);
}

Status leave_out_pc_only(ExportSnapshot& copy, const std::string& level, std::string_view map, quest::ConversionReport& report) {
    const std::vector<PcOnlyThing> things = pc_only_things({copy.document, copy.graphs.get(), copy.events.get(), copy.mode, map});
    if (Status left = leave_out(copy, things, level, map, report); !left.ok()) return left;
    copy.document.script_const_edits.clear();
    copy.document.stock_graph_edits.clear();
    std::erase_if(copy.document.canvas_edits, is_button_edit);
    copy.stock_scripts_only = true;
    return {};
}

}  // namespace echo::ui
