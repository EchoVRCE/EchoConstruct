#include <ui/rules_gaps.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/object_names.hpp>
#include <ui/stock_scripts.hpp>

namespace echo::ui {
namespace {

namespace gp = model::gameplay;

// The scripts of the game that run a whole match: arena, combat, and the lobby's small court.
constexpr u64                kCombatRulesScript = 0x6FA8CC9CD721A563ull;
constexpr std::array<u64, 3> kRulesScripts{0x08317E89CC3AE611ull, kCombatRulesScript, 0x557807C73B06750Full};
constexpr std::array<u64, 2> kMatchRules{0x08317E89CC3AE611ull, kCombatRulesScript};   // these end a match; the lobby's court never does
constexpr u64                kGoHomeScript = 0xC7A0B2702ADF162Bull;                     // mp_game_client_state
constexpr std::array<u64, 2> kPodiumScripts{0xD4653FC2065E8184ull, 0xDCE0B402B8A996B5ull};   // their buttons send "ready" for both teams
// These sit on their object and wait for the match to start.
constexpr u64 kDiscScript = 0x38965D90A823F03Full;
constexpr u64 kCaptureScript = 0xCDFB3188071A31C0ull, kCaptureRules = 0xB7D10BCFFCB2A780ull;

constexpr std::string_view kUnlockCapture = "R15NetCaptureVolumeUnlockNode";
constexpr std::string_view kDiscScoring = "R15NetFlagEnableScoring";
constexpr std::string_view kGoalScoring = "R15NetFlagBaseEnableScoring";
constexpr std::string_view kSetSharedSymbol = "R15NetSetSymbol";

constexpr u64 kAnyComponent = ~0ull;
constexpr u64 kDiscComponent = 0x2FC5DECB5878568Dull, kGoalComponent = 0xC7B18A0591226FCDull;   // as the game's scripts name them

constexpr std::string_view kCaptureKit = "combat_capture_point";
constexpr u64              kDysonCapturePoint = 0x511822C28F234D84ull;   // the kit's own piece keeps this name

constexpr u32 kPlayersPerTeam = 5;

u64 name_hash(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

struct OwnSteps {
    bool unlocks_capture{}, disc_scores{}, goals_open{}, match_runs{}, blue_ready{}, orange_ready{}, goes_home{};
};

constexpr u64 kBlueReady = 0x70F8CFCD41C4DE99ull, kOrangeReady = 0x1D108D26ADA8C1DDull;   // nevt_blue_team_ready, nevt_red_team_ready

bool leaves_the_match(const script::GraphNode& node) { return node.type == "R15NetReturnToLobbyNode" || node.type == "R15LeaveMPGameNode"; }

// The event alone sends nobody home: a script on the player's own machine has to hear it.
bool ends_match(const script::AuthoredGraph& graph) {
    static const u64 kToLobby = name_hash("nevt_return_to_lobby");
    return std::ranges::any_of(graph.nodes, [](const script::GraphNode& node) {
        if (node.type == "R15NetReturnToLobbyNode") return true;
        const std::string_view port = script::event_send_port(node.type);
        const auto             event = node.literals.find(std::string(port));
        return !port.empty() && event != node.literals.end() && event->second.bits == kToLobby;
    });
}

// Behind "am I the server" a step runs on the server alone and moves no player.
bool takes_player_home(const script::AuthoredGraph& graph) {
    if (std::ranges::none_of(graph.nodes, leaves_the_match)) return false;
    const std::unordered_map<u32, u32>              server_exits = gamemode::server_exit_map(graph);
    std::unordered_map<u32, std::vector<u32>>       next;
    std::unordered_set<u32>                         seen, entered;
    for (const script::ExecLink& link : graph.links) {
        entered.insert(link.to);
        const auto server = server_exits.find(link.from);
        if (server == server_exits.end() || server->second != link.exit) next[link.from].push_back(link.to);
    }
    std::vector<u32> open;
    for (const script::GraphNode& node : graph.nodes)
        if (!entered.contains(node.id)) open.push_back(node.id);
    while (!open.empty()) {
        const u32 id = open.back();
        open.pop_back();
        if (!seen.insert(id).second) continue;
        if (const script::GraphNode* node = graph.node(id); node != nullptr && leaves_the_match(*node)) return true;
        if (const auto to = next.find(id); to != next.end()) open.insert(open.end(), to->second.begin(), to->second.end());
    }
    return false;
}

void read_steps(const script::AuthoredGraph& graph, OwnSteps& steps) {
    steps.goes_home |= takes_player_home(graph);
    static const u64 kState = name_hash("game_state"), kRunning = name_hash("main_loop_update"), kOpenGoals = name_hash("nevt_enable_scoring");
    const auto may_be = [&](const script::GraphNode& node, std::string_view port, auto&& wanted) {
        const auto wired = [&](u32 to, const std::string& in) { return to == node.id && in == port; };
        if (std::ranges::any_of(graph.data, [&](const script::DataLink& d) { return wired(d.to, d.in_port); })) return true;
        if (std::ranges::any_of(graph.reads, [&](const script::VariableRead& r) { return wired(r.node, r.port); })) return true;
        const auto literal = node.literals.find(std::string(port));
        return literal != node.literals.end() && wanted(literal->second.bits);
    };
    const auto is = [](u64 value) { return [value](u64 bits) { return bits == value; }; };
    for (const script::GraphNode& node : graph.nodes) {
        if (node.type == kUnlockCapture) steps.unlocks_capture = true;
        else if (node.type == kGoalScoring) steps.goals_open = true;
        else if (node.type == kDiscScoring) steps.disc_scores |= may_be(node, "arg1", [](u64 bits) { return bits != 0; });
        else if (node.type == kSetSharedSymbol) steps.match_runs |= may_be(node, "name", is(kState)) && may_be(node, "value", is(kRunning));
        else if (const std::string_view port = script::event_send_port(node.type); !port.empty()) {
            steps.goals_open |= may_be(node, port, is(kOpenGoals));
            steps.blue_ready |= may_be(node, port, is(kBlueReady));
            steps.orange_ready |= may_be(node, port, is(kOrangeReady));
        }
    }
}

// A trigger zone or a button that sends it; every event of the game also lists the game's own scripts, which may not be here.
bool map_sends(const script::EventRegistry* events, u64 event) {
    const script::EventRef* found = events != nullptr ? events->find(event) : nullptr;
    return found != nullptr && std::ranges::any_of(found->sources, [](const script::EventSource& s) {
        return s.kind == script::EventSourceKind::TriggerEnter || s.kind == script::EventSourceKind::TriggerExit
            || s.kind == script::EventSourceKind::StockButton || s.kind == script::EventSourceKind::ScreenButton;
    });
}

std::vector<ActorId> objects_with(const model::Document& doc, std::string_view type) {
    const CsNameHash     system = codecs::system_of_type(type);
    std::vector<ActorId> out;
    for (const model::Actor& actor : doc.actors) {
        if (std::ranges::find(actor.components, system, &model::ComponentInstance::system) != actor.components.end()) out.push_back(actor.id);
    }
    return out;
}

// Only what the maker placed: every combat starting map also holds Dyson's capture point, because the match's scripts name it.
std::vector<ActorId> placed_capture_points(const model::Document& doc) {
    if (std::ranges::find(doc.level.kits, kCaptureKit, &model::KitInstance::key) == doc.level.kits.end()) return {};
    std::vector<ActorId>         points = objects_with(doc, "CR15NetCaptureVolumeCRWin10");
    const persist::KitMembership copies = persist::kit_membership(doc, {});
    std::erase_if(points, [&](ActorId id) {
        const u64 nodeid = static_cast<u64>(model::find_actor(doc, id)->nodeid);
        return nodeid != kDysonCapturePoint && !copies.nodeids.contains(nodeid);
    });
    return points;
}

// By place in the team.
std::vector<gp::Spawn> team_spawns(const gp::Gameplay& game, gp::Team team) {
    std::vector<gp::Spawn> out;
    std::ranges::copy_if(game.spawns, std::back_inserter(out), [&](const gp::Spawn& s) { return s.kind == gp::SpawnKind::Team && s.team == team; });
    std::ranges::sort(out, {}, &gp::Spawn::slot);
    return out;
}

void spawn_gaps(const gp::Gameplay& game, std::vector<RulesGap>& out) {
    const std::array teams{std::pair{gp::Team::Blue, team_spawns(game, gp::Team::Blue)}, std::pair{gp::Team::Orange, team_spawns(game, gp::Team::Orange)}};
    if (teams[0].second.empty() || teams[1].second.empty()) return;
    for (const auto& [team, spawns] : teams) {
        const u32 needed = std::min(static_cast<u32>(spawns.size()), kPlayersPerTeam);
        u32       missing = 0;
        while (missing < needed && spawns[missing].slot == missing) ++missing;
        if (missing == needed) continue;
        RulesGap& gap = out.emplace_back();
        gap.kind = RulesGapKind::SpawnNumbers;
        for (const gp::Spawn& spawn : spawns) gap.actors.push_back(spawn.actor);
        gap.message = "Team " + std::string(gp::team_name(team)) + " has no spawn point number " + std::to_string(gp::spawn_id(team, missing))
                    + ", so two of its players may start at the same spot.";
        gap.hint = "The game counts blue spawn points from 0 and orange ones from 100, without gaps.";
        gap.fix_label = "Number them in order";
    }
}

Status refused(std::string message) {
    return Status(std::vector{Diagnostic{Severity::Blocking, "UI.RULES_GAP", std::move(message), {}, {}}});
}

script::Literal literal(script::PinType type, u64 bits) {
    script::Literal out;
    out.type = type;
    out.bits = bits;
    return out;
}

// Steps in one row, each after the one before it.
struct Row {
    script::AuthoredGraph graph;

    void add(std::string_view type, std::vector<std::pair<std::string, script::Literal>> literals = {}) {
        script::GraphNode node;
        node.id = static_cast<u32>(graph.nodes.size()) + 1;
        node.type = type;
        node.x = static_cast<float>(graph.nodes.size()) * 260.f;
        node.literals.insert(std::make_move_iterator(literals.begin()), std::make_move_iterator(literals.end()));
        if (!graph.nodes.empty()) graph.links.push_back({node.id - 1, 0, node.id});
        graph.nodes.push_back(std::move(node));
    }
    void wait(f32 seconds) { add("DelayNode", {{"time", literal(script::PinType::Real, std::bit_cast<u32>(seconds))}}); }
    void on_each(std::span<const ActorId> actors, std::string_view type, u64 component, bool on = false) {
        for (const ActorId id : actors) {
            add(type, {{"actor", literal(script::PinType::Actor, static_cast<u32>(id))}, {"component", literal(script::PinType::Symbol, component)}});
            if (on) graph.nodes.back().literals.emplace("arg1", literal(script::PinType::Bool, 1));
        }
    }
};

Status number_in_order(EditorController& c, std::span<const ActorId> actors) {
    const CsNameHash             system = codecs::system_of_type(registry::kSpawnPointType);
    const std::optional<FieldId> id_field = codecs::record_field_id(system, "id");
    const gp::Gameplay           game = gp::read_gameplay(c.document());
    const auto                   first = std::ranges::find_first_of(game.spawns, actors, {}, &gp::Spawn::actor);
    if (!id_field || first == game.spawns.end()) return refused("Those spawn points are no longer in the map.");
    std::vector<FieldWrite> writes;
    u32                     slot = 0;
    for (const gp::Spawn& spawn : team_spawns(game, first->team)) {
        const u32 id = gp::spawn_id(first->team, slot++);
        if (id == spawn.id) continue;
        const model::Actor* actor = model::find_actor(c.document(), spawn.actor);
        const auto          component = std::ranges::find(actor->components, system, &model::ComponentInstance::system);
        const auto          field = std::ranges::find(component->fields, *id_field, [](const auto& f) { return f.first; });
        if (field == component->fields.end()) return refused("A spawn point has no number to change.");
        model::FieldValue value = field->second;
        value.v = id;
        writes.push_back({spawn.actor, static_cast<int>(component - actor->components.begin()), *id_field, std::move(value)});
    }
    if (writes.empty()) return {};
    return c.commit_component_fields(writes, "Number the spawn points in order");
}

bool go_home_switched_off(const model::Document& doc) {
    return std::ranges::any_of(persist::script_rows(doc), [](const persist::ScriptRow& row) { return row.asset == kGoHomeScript && !row.on; });
}

// The map only names the script; every player has it in his own game.
Status bring_go_home_script(EditorController& c, ActorId fallback_host) {
    const std::string      label = "Take players to the lobby after the match";
    const model::Document& doc = c.document();
    const auto             commit = [&](Result<persist::AuthoredCommand> made) {
        if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        return c.submit_command(std::move(made.value()), label);
    };
    if (go_home_switched_off(doc)) return commit(persist::author_set_stock_script(doc, kGoHomeScript, true));

    const Result<CsNameHash> system = script::script_component_system();
    if (!system.has_value()) return Status(std::vector<Diagnostic>(system.diagnostics().begin(), system.diagnostics().end()));
    model::ComponentInstance row;
    row.system = system.value();
    row.instance_name = rad_hash("mp_game_client_state");
    const auto put = [&](FieldId id, registry::ValueKind kind, auto value) {
        model::FieldValue field;
        field.kind = kind;
        field.v = value;
        row.fields.emplace_back(id, std::move(field));
    };
    const auto set = [&](std::string_view name, registry::ValueKind kind, auto value) {
        const std::optional<FieldId> id = codecs::record_field_id(row.system, name);
        if (id) put(*id, kind, value);
        return id.has_value();
    };
    // As on the script's row in all six levels of the game that have it. What the flag 0x20 does isn't known; most scripts lack it.
    constexpr u32 kNone = 0xFFFF, kFlags = 0x20;
    const bool    known = set("scriptasset", registry::ValueKind::U64, kGoHomeScript) && set("actorid", registry::ValueKind::U32, kNone)
                       && set("numpooled", registry::ValueKind::U32, kNone) && set("component_flags", registry::ValueKind::U32, kFlags);
    if (!known) return refused("This editor can't add a script to an object.");
    // The row's value tables stay empty: count, capacity, growth step, alignment and flags each. The growth step is 32 in every script row of the game.
    constexpr u32 kTables = 12, kWords = 5, kGrowthStep = 2;
    for (u32 table = 0; table < kTables; ++table)
        put(FieldId{static_cast<u32>(registry::kFieldNestedBase) + table * kWords + kGrowthStep}, registry::ValueKind::U64, u64{32});
    return commit(persist::author_add_component(doc, script::level_script_owner(doc).value_or(fallback_host), std::move(row), label));
}

}  // namespace

std::vector<RulesGap> rules_gaps(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name,
                                 const script::EventRegistry* events, bool private_combat) {
    static const script::GraphStore kNoGraphs;
    const script::GraphStore&       store = graphs != nullptr ? *graphs : kNoGraphs;
    std::unordered_set<u64>         game_scripts;
    std::vector<ActorId>            combat_rules, enders;
    OwnSteps                        own;
    for (const script::Attached& on : script::attached_scripts(doc, store, map_name)) {
        if (!on.graph && on.asset == kCombatRulesScript) combat_rules.push_back(on.actor);
        if (!on.graph && std::ranges::find(kMatchRules, on.asset) != kMatchRules.end()) enders.push_back(on.actor);
        if (!on.graph) game_scripts.insert(on.asset);
        else if (const auto graph = store.get(*on.graph)) {
            read_steps(*graph, own);
            if (ends_match(*graph)) enders.push_back(on.actor);
        }
    }
    std::vector<RulesGap> out;
    const auto            in_map = [&](u64 asset) { return game_scripts.contains(asset); };
    // An exported map holds its maker's scripts only as built modules. One of them may take the players home.
    const bool unread_script = !std::ranges::all_of(game_scripts, is_game_script);
    if (!enders.empty() && !own.goes_home && !in_map(kGoHomeScript) && !unread_script && doc.level.mode != model::StoredMode::Social) {
        out.push_back({RulesGapKind::NobodyGoesHome, std::move(enders),
                       "When the match is over, players stay in it: nothing in this map takes them back to the lobby.",
                       go_home_switched_off(doc) ? "The game's script for that is switched off in this map. The button switches it on, and Ctrl+Z switches it off again."
                                                 : "The game has a script for that. The button puts it into your map, and Ctrl+Z takes it out again.",
                       "Take players to the lobby"});
    }
    if (private_combat && !combat_rules.empty() && std::ranges::none_of(kPodiumScripts, in_map)
        && !((own.blue_ready || map_sends(events, kBlueReady)) && (own.orange_ready || map_sends(events, kOrangeReady)))) {
        out.push_back({RulesGapKind::NobodyReady, std::move(combat_rules),
                       "A private match never starts in this map: it waits until both teams are ready, and nothing here lets them say so.",
                       "Add \"Match podium\" from the Library. Public matches start without it.", {}});
    }
    if (std::ranges::any_of(kRulesScripts, in_map)) return out;

    const gp::Gameplay game = gp::read_gameplay(doc);
    const auto         name_of = [&](const std::vector<ActorId>& actors) { return shown_object_name(*model::find_actor(doc, actors.front())); };

    std::vector<ActorId> captures;
    if (!own.unlocks_capture && !(own.match_runs && game_scripts.contains(kCaptureScript) && game_scripts.contains(kCaptureRules))) {
        captures = placed_capture_points(doc);
    }
    if (!captures.empty()) {
        std::string message = "Nobody can take " + name_of(captures) + ": a capture point starts locked, and no script in this map unlocks it.";
        out.push_back({RulesGapKind::CaptureLocked, std::move(captures), std::move(message),
                       "Points for holding it come from a script too.", "Unlock it at the start"});
    }
    std::vector<ActorId> payloads = objects_with(doc, "CR15NetPayloadCRWin10");
    if (!payloads.empty() && !own.match_runs) {
        std::string message = name_of(payloads) + " won't move: a payload only moves while the match runs, and no script in this map says that it does.";
        out.push_back({RulesGapKind::PayloadStopped, std::move(payloads), std::move(message),
                       "In a script, set the shared value game_state to main_loop_update when the teams may push it.", {}});
    }
    if (!game.goals.empty()) {
        std::vector<ActorId> discs, goals;
        for (const gp::Disc& disc : game.discs) discs.push_back(disc.actor);
        for (const gp::Goal& goal : game.goals) goals.push_back(goal.actor);
        if (!discs.empty() && !own.disc_scores && !(own.match_runs && game_scripts.contains(kDiscScript))) {
            out.push_back({RulesGapKind::DiscCantScore, std::move(discs),
                           "The disc can't score: it starts with scoring off, and no script in this map turns it on.",
                           "The points for a goal come from a script too.", "Let it score from the start"});
        }
        if (!own.goals_open && !map_sends(events, name_hash("nevt_enable_scoring"))) {
            out.push_back({RulesGapKind::GoalShuts, std::move(goals),
                           "Only the first goal counts: a goal shuts after each score, and no script in this map opens it again.",
                           "Bring the disc back within 3 seconds of a goal, or it may count again.", "Open it again after 3 seconds"});
        }
    }
    spawn_gaps(game, out);
    return out;
}

Status repair_rules_gap(EditorController& c, RulesGapKind kind, std::span<const ActorId> actors) {
    if (kind == RulesGapKind::SpawnNumbers) return number_in_order(c, actors);
    const auto gone = [&](ActorId id) { return model::find_actor(c.document(), id) == nullptr; };
    if (actors.empty() || std::ranges::any_of(actors, gone)) return refused("That object is no longer in the map.");
    if (kind == RulesGapKind::NobodyGoesHome) return bring_go_home_script(c, actors.front());

    constexpr f32    kLevelIsUp = 1.f;
    Row              row;
    std::string_view name, label;
    switch (kind) {
        case RulesGapKind::CaptureLocked:
            name = "unlock_capture_points", label = "Unlock the capture points at the start";
            row.add("OnStart");
            row.wait(kLevelIsUp);
            row.add("R15NetIsServerNode");
            row.on_each(actors, kUnlockCapture, kAnyComponent);
            break;
        case RulesGapKind::DiscCantScore:
            name = "disc_can_score", label = "Let the disc score from the start";
            row.add("OnStart");
            row.wait(kLevelIsUp);
            row.on_each(actors, kDiscScoring, kDiscComponent, true);
            break;
        case RulesGapKind::GoalShuts:
            name = "goals_open_again", label = "Open the goals again after each score";
            row.add("OnEvent", {{"component", literal(script::PinType::Symbol, kGoalComponent)},
                                {"event", literal(script::PinType::Symbol, name_hash("delegate_OnFlagBaseScore"))}});
            row.wait(3.f);   // as the game's own small court does
            row.on_each(actors, kGoalScoring, kGoalComponent);
            break;
        default: return refused("This needs a script of your own.");
    }
    BatchScope                batch(c, std::string(label), false);
    const Result<std::string> stored = detail::store_level_graph(c, name, actors.front(), std::move(row.graph), label);
    if (!stored.has_value()) return Status(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    batch.commit();
    return {};
}

}  // namespace echo::ui
