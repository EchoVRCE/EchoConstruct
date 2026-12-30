#include <echo/assembler/level_script_reach.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <set>

namespace echo {
namespace {

bool holds(std::span<const u8> bytes, std::string_view text) {
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find(text) != std::string_view::npos;
}

// Every game script carries its symbols, which name the class of each node in it.
constexpr std::array<std::string_view, 7> kPickingNodes{
    "NODEIDTOACTOREXPRESSION::NODEIDTOACTOREXPRESSION", "LISTITEMATINDEXEXPRESSION::LISTITEMATINDEXEXPRESSION",
    "LISTEXPRESSION::LISTEXPRESSION",                   "ACTORHASTAGEXPRESSION::ACTORHASTAGEXPRESSION",
    "SYMBOLCONCATEXPRESSION::SYMBOLCONCATEXPRESSION",   "STRINGTOSYMBOL::STRINGTOSYMBOL",
    "INTTOSYMBOL::INTTOSYMBOL"};

bool names_its_nodes(std::span<const u8> module) { return holds(module, "NODE::") || holds(module, "EXPRESSION::"); }

// Parts of the class names of nodes that may move, show, hide, recolour, spawn or swap an object, or hand one to other logic.
constexpr std::array<std::string_view, 22> kChangingNodes{"TRANSFORM", "TELEPORT", "POSITION", "ROTATION", "SCALE",    "PARENT",
                                                          "ATTACH",    "VELOCITY", "PHYS",     "ANIM",     "ACTOR",    "COMPONENT",
                                                          "MODEL",     "SCENESET", "SPAWN",    "SWAP",     "EXTERNALFUNCTION",
                                                          "MATERIAL",  "COLLISION", "DECAL",   "VISIB",    "DESTROY"};

bool changes_objects(std::string_view node_class) {
    return !node_class.starts_with("DEBUG") && !node_class.ends_with("EXPRESSION")
           && std::ranges::any_of(kChangingNodes, [&](std::string_view part) { return node_class.find(part) != std::string_view::npos; });
}

// Nodes that give a value to another script, or run one.
bool hands_values_on(std::string_view node_class) {
    constexpr std::array<std::string_view, 4> kHanding{"EXTERNALFUNCTION", "BLACKBOARD", "SUBSCRIPT", "INCLUDE"};
    return !node_class.ends_with("EXPRESSION")
           && std::ranges::any_of(kHanding, [&](std::string_view part) { return node_class.find(part) != std::string_view::npos; });
}

template <class Is>
bool any_node(std::span<const u8> module, Is&& is) {
    const std::string_view text(reinterpret_cast<const char*>(module.data()), module.size());
    for (std::size_t at = text.find("NODE::"); at != std::string_view::npos; at = text.find("NODE::", at + 1)) {
        std::size_t first = at;
        while (first > 0 && ((text[first - 1] >= 'A' && text[first - 1] <= 'Z') || (text[first - 1] >= '0' && text[first - 1] <= '9'))) --first;
        if (is(text.substr(first, at + 4 - first))) return true;
    }
    return false;
}

bool module_changes_objects(std::span<const u8> module) { return any_node(module, changes_objects); }

bool graph_changes_objects(const script::AuthoredGraph& graph) {
    return std::ranges::any_of(graph.nodes, [](const script::GraphNode& n) {
        std::string type = n.raw ? n.raw->node.type_class : n.type;
        std::ranges::transform(type, type.begin(), [](unsigned char c) { return static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c); });
        return changes_objects(type);
    });
}

void scripts_on(const model::Actor& actor, std::set<u64>& out) {
    static const CsNameHash system = codecs::system_of_type("CScriptCRWin10");
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != system) continue;
        if (const u64 script = codecs::script_asset_of(c).value_or(0); script != ~u64{0}) out.insert(script);
    }
}

// The game scripts the level's objects run; the project's own graphs are left out.
std::set<u64> game_scripts(const model::Document& doc, const script::GraphStore* graphs, std::string_view map) {
    std::set<u64> out;
    for (const model::Actor& actor : doc.actors) scripts_on(actor, out);
    if (graphs != nullptr)
        for (const script::Attached& a : script::attached_scripts(doc, *graphs, map))
            if (a.graph) out.erase(a.asset);
    return out;
}

// Steps that only wait, decide, count, play a sound, shake a controller, send an event, or change a light's colour or
// brightness or the look of the whole picture. Not here: a light's reach or place, and what gives a value to another script.
constexpr auto kStillNodes = std::to_array<std::string_view>({
    script::kBranchType,   script::kSetVariableType, script::kSendEventType,   script::kPassThroughType, script::kEndType,
    script::kWaitUntilType, script::kForkType,       script::kWhileType,       script::kRepeatType,      script::kShuffleType,
    script::kRandomType,   script::kForLoopType,     script::kToggleType,      script::kWaitEventType,   script::kJoinType,
    script::kSwitchType,   script::kCallFunctionType, "DelayNode",             "RandomDelayNode",        "WaitAFrameNode",
    "SyncNode",            "SendEventNode",          "SendEventGlobalNode",    "R15NetSendEventNode",    "PlaySoundNode",
    "StopSoundNode",       "SendSoundEventAtPointNode", "SetSoundRtpcNode",    "SetSound2DRTPCNode",     "SetSoundStateNode",
    "SetSoundSwitchNode",  "WwiseEvent2DNode",       "ControllerShakeNode",  script::kLimitType,
    script::kSetVariableByNameType, script::kSetFunctionOutputType, "SendTaggedEventNode",
    "R15NetSetFlag",                "R15NetSetInt",                 "R15NetSetReal",
    "R15NetSetSymbol",              "R15RumbleNode",                "R15RumbleHandNode",
    "EnableSoundEmitterNode",       "SetAmbientSoundRTPCNode",      "SetAmbientSoundSwitchNode",
    "SendAmbientSoundEventNode",    "SendAmbientSoundActionNode",   "SoundVolumeSetSwitchNode",
    "OpenSoundPortalNode",          "RegisterSoundRtpcQueryNode",   "UnregisterSoundRtpcQueryNode",
    "SetLightIntensityNode",        "SetLightColorNode",            "SetLevelLightIntensityNode",
    "SetLevelLightColorNode",       "SetModelLightIntensityNode",   "SetModelLightColorNode",
    "FadeLevelLightsNode",          "FadeModelLightsNode",          "R15FrisbeeSetLightIntensityNode",
    "R15FrisbeeSetLightColorNode",  "SetFullScreenBloomNode",       "SetFullScreenExposureNode",
    "SetFullScreenTintNode"});

// Only a step another one leads to can act: a value node does nothing by itself. What the editor has no node for counts
// as acting.
bool is_still(const script::AuthoredGraph& graph) {
    if (!graph.plays.empty() || !graph.entry_folds.empty() || !graph.raw_edges.empty() || !graph.raw_functions.empty()
        || !graph.raw_variables.empty() || std::ranges::any_of(graph.nodes, [](const script::GraphNode& n) { return n.raw.has_value(); }))
        return false;
    return std::ranges::all_of(graph.links, [&](const script::ExecLink& link) {
        const script::GraphNode* step = graph.node(link.to);
        return step != nullptr && (std::ranges::find(kStillNodes, step->type) != kStillNodes.end() || step->type.starts_with("DebugPrint"));
    });
}

// Read as a script whose one node changes nothing.
constexpr std::string_view kStillModule = "ONEOFTHEMAPSOWNSTILLSCRIPTSNODE::";

// The type under which with_own_scripts answers with the ids of the objects; no game file has it.
u64 own_reach_type() {
    static const u64 type = static_cast<u64>(rad_hash("objects the map's own scripts act on"));
    return type;
}
constexpr u64 kAnyObject = ~u64{0};

bool picks_while_running(std::span<const u8> module) {
    return std::ranges::any_of(kPickingNodes, [&](std::string_view node) { return holds(module, node); });
}

}  // namespace

bool module_changes_any_object(std::span<const u8> module) {
    return !names_its_nodes(module) || (picks_while_running(module) && module_changes_objects(module));
}

ScriptReach LevelScriptReach::strict() && {
    if (reach.any_actor.empty()) reach.any_actor = std::move(stock_picks);
    return std::move(reach);
}

LevelScriptReach level_script_reach(const model::Document& doc, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                                    std::string_view map, const StockFileFetch* files) {
    LevelScriptReach             out;
    bool                         unreadable = false;
    std::vector<std::vector<u8>> modules;
    std::vector<std::string>     names;
    for (const u64 script : game_scripts(doc, graphs, map)) {
        std::vector<u8> bytes;
        if (files == nullptr || !(*files)(static_cast<u64>(rad_hash("StreamingScriptWin10")), script, bytes) || !names_its_nodes(bytes)) {
            unreadable = true;
            continue;
        }
        if (out.stock_picks.empty() && picks_while_running(bytes))
            out.stock_picks = "One of the game's scripts in this map picks objects while the game runs, so it could be any object of the map.";
        modules.push_back(std::move(bytes));
        names.push_back(foundation::id_name(script, foundation::IdKind::Script));
    }
    const std::vector<std::span<const u8>> spans(modules.begin(), modules.end());
    ScriptReachInput in;
    in.document = &doc;
    in.graphs = graphs;
    in.catalog = catalog;
    in.files = spans;
    in.file_names = names;
    out.reach = script_reach(in);
    if (unreadable && out.reach.any_actor.empty())
        out.reach.any_actor = "A script the map runs could not be read, so it could reach any object of the map.";
    return out;
}

ScriptReach objects_scripts_change(const model::Document& doc, const script::GraphStore* graphs, const script::NodeCatalog* catalog,
                                   std::string_view map, const StockFileFetch* files) {
    script::GraphStore changing;
    if (graphs != nullptr)
        for (const std::string& name : graphs->names())
            if (const std::shared_ptr<const script::AuthoredGraph> g = graphs->get(name); g && graph_changes_objects(*g)) changing.set(name, g);

    std::string                  unreadable;
    std::vector<std::vector<u8>> modules;
    for (const u64 script : game_scripts(doc, graphs, map)) {
        std::vector<u8> bytes;
        if (files == nullptr || !(*files)(static_cast<u64>(rad_hash("StreamingScriptWin10")), script, bytes) || !names_its_nodes(bytes))
            unreadable = "A script the map runs could not be read, so it could change any object of the map.";
        else if (module_changes_objects(bytes))
            modules.push_back(std::move(bytes));
    }
    const std::vector<std::span<const u8>> spans(modules.begin(), modules.end());
    ScriptReachInput in;
    in.document = &doc;
    in.graphs = &changing;
    in.catalog = catalog;
    in.files = spans;
    ScriptReach out = script_reach(in);
    if (out.any_actor.empty()) out.any_actor = std::move(unreadable);
    return out;
}

std::unordered_set<u64> still_own_scripts(const model::Document& doc, const script::GraphStore* graphs, std::string_view map) {
    std::unordered_set<u64> out;
    if (graphs == nullptr) return out;
    for (const script::Attached& row : script::attached_scripts(doc, *graphs, map)) {
        const std::shared_ptr<const script::AuthoredGraph> graph = row.graph ? graphs->get(*row.graph) : nullptr;
        if (graph && is_still(*graph)) out.insert(row.asset);
    }
    return out;
}

ScriptReach own_scripts_reach(const model::Document& doc, const script::GraphStore* graphs, const script::NodeCatalog* catalog, std::string_view map) {
    ScriptReach out;
    if (graphs == nullptr) return out;
    static const CsNameHash      system = codecs::system_of_type("CScriptCRWin10");
    script::GraphStore           acting, picking;
    std::vector<std::vector<u8>> values;   // stored on the script's own row, which may name an object too
    for (const script::Attached& row : script::attached_scripts(doc, *graphs, map)) {
        const std::shared_ptr<const script::AuthoredGraph> graph = row.graph ? graphs->get(*row.graph) : nullptr;
        if (!graph || is_still(*graph)) continue;
        acting.set(*row.graph, graph);
        // A graph with nodes only the game knows is a copy of a game script, and picks what that one picked.
        if (graph_changes_objects(*graph) && std::ranges::none_of(graph->nodes, [](const script::GraphNode& n) { return n.raw.has_value(); }))
            picking.set(*row.graph, graph);
        const model::Actor* host = model::find_actor(doc, row.actor);
        if (host == nullptr) continue;
        for (const model::ComponentInstance& c : host->components) {
            if (c.system != system || c.instance_name != row.instance) continue;
            for (const auto& [field, value] : c.fields) {
                if (const auto* bytes = std::get_if<std::vector<u8>>(&value.v)) values.push_back(*bytes);
            }
        }
    }
    if (acting.names().empty()) return out;
    const std::vector<std::span<const u8>> spans(values.begin(), values.end());
    const std::unordered_set<u64>          no_components;
    ScriptReachInput in;
    in.document = &doc;
    in.graphs = &acting;
    in.catalog = catalog;
    in.files = spans;
    in.hosts = &no_components;
    out = script_reach(in);
    in.graphs = &picking;
    in.files = {};
    out.any_actor = script_reach(in).any_actor;
    return out;
}

StockFileFetch with_own_scripts(StockFileFetch files, std::unordered_set<u64> still, const ScriptReach& reach) {
    files = with_still_scripts(std::move(files), std::move(still));
    std::vector<u64> ids = reach.any_actor.empty() ? reach.actors : std::vector<u64>{kAnyObject};
    if (ids.empty()) return files;
    return [files = std::move(files), ids = std::move(ids)](u64 type, u64 key, std::vector<u8>& out) {
        if (type != own_reach_type()) return files(type, key, out);
        const auto* first = reinterpret_cast<const u8*>(ids.data());
        out.assign(first, first + ids.size() * sizeof(u64));
        return true;
    };
}

OwnScriptObjects own_script_objects(const StockFileFetch* files) {
    OwnScriptObjects out;
    std::vector<u8>  bytes;
    if (files == nullptr || !(*files)(own_reach_type(), 0, bytes)) return out;
    for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); at += sizeof(u64)) {
        u64 id;
        std::memcpy(&id, bytes.data() + at, sizeof id);
        if (id == kAnyObject) out.any = true;
        else out.objects.insert(id);
    }
    return out;
}

StockFileFetch with_still_scripts(StockFileFetch files, std::unordered_set<u64> still) {
    if (still.empty()) return files;
    return [files = std::move(files), still = std::move(still)](u64 type, u64 key, std::vector<u8>& out) {
        if (!still.contains(key) || type != static_cast<u64>(rad_hash("StreamingScriptWin10"))) return files(type, key, out);
        out.assign(kStillModule.begin(), kStillModule.end());
        return true;
    };
}

bool is_still_script(u64 asset, const StockFileFetch* files) {
    std::vector<u8> bytes;
    return files != nullptr && (*files)(static_cast<u64>(rad_hash("StreamingScriptWin10")), asset, bytes)
           && std::ranges::equal(bytes, kStillModule, {}, {}, [](char c) { return static_cast<u8>(c); });
}

ScriptReach script_values_change(const model::Document& doc, const std::unordered_set<u64>& hosts, const StockFileFetch* files) {
    ScriptReach out;
    std::unordered_set<u64> next = hosts, reached;
    std::set<u64> read;
    while (!next.empty()) {
        std::unordered_set<u64>      acting;
        std::vector<std::vector<u8>> modules;
        bool                         hands_on = false;
        for (const model::Actor& actor : doc.actors) {
            const u64 id = static_cast<u64>(actor.nodeid);
            if (!next.contains(id)) continue;
            std::set<u64> scripts;
            scripts_on(actor, scripts);
            for (const u64 script : scripts) {
                std::vector<u8> bytes;
                if (files == nullptr || !(*files)(static_cast<u64>(rad_hash("StreamingScriptWin10")), script, bytes) || !names_its_nodes(bytes)) {
                    out.any_actor = "a changed script value is on an object whose script can't be read";
                    return out;
                }
                const bool hands = any_node(bytes, hands_values_on);
                if (!hands && !module_changes_objects(bytes)) continue;
                if (picks_while_running(bytes)) {
                    out.any_actor = "a changed script value is on an object whose script picks what it moves or hides while the game runs";
                    return out;
                }
                acting.insert(id);
                hands_on |= hands;
                if (read.insert(script).second) modules.push_back(std::move(bytes));
            }
        }
        if (acting.empty()) break;
        const std::vector<std::span<const u8>> spans(modules.begin(), modules.end());
        ScriptReachInput in;
        in.document = &doc;
        in.files = spans;
        in.hosts = &acting;
        next.clear();
        for (const u64 id : script_reach(in).actors)
            if (reached.insert(id).second && hands_on && !hosts.contains(id)) next.insert(id);
    }
    out.actors.assign(reached.begin(), reached.end());
    std::ranges::sort(out.actors);
    return out;
}

}  // namespace echo
