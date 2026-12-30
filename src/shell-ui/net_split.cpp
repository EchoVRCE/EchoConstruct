#include <ui/net_split.hpp>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/server_program.hpp>
#include <ui/finding_text.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/object_names.hpp>

#include <algorithm>
#include <charconv>
#include <cctype>
#include <initializer_list>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::net {

namespace {

using script::AuthoredGraph;
using script::GraphNode;

detail::SplitMutant g_mutant = detail::SplitMutant::None;

// Catalogue class names (node_classes.tsv), compared without case against the node type.
constexpr std::string_view kMoveClasses[] = {"TRANSFORMSETPOSITIONNODE",          "TRANSFORMSETROTATIONNODE",       "TRANSFORMSETPARENTNODE",
                                             "TRANSFORMDETACHFROMPARENTNODE",     "TELEPORTNODE",                   "PHYSICSSETLOCALVELOCITYNODE",
                                             "PHYSICSSETWORLDVELOCITYNODE",       "PHYSICSSETLOCALANGULARVELOCITYNODE",
                                             "PHYSICSSETWORLDANGULARVELOCITYNODE"};
constexpr std::string_view kSoundClasses[] = {"PLAYSOUNDNODE",      "SENDSOUNDEVENTATPOINTNODE", "ENABLESOUNDEMITTERNODE",
                                              "SETSOUNDRTPCNODE",   "SETSOUNDSTATENODE",         "SETSOUNDSWITCHNODE"};
// Nodes that make something appear, disappear or play, beside the screen, move and sound effects.
constexpr std::string_view kShowClasses[] = {"ENABLEACTORNODE",    "ENABLECOMPONENTSNODE", "SHOWLIGHTNODE",
                                             "SHOWLEVELLIGHTNODE", "SHOWMODELLIGHTNODE",   "PARTICLEEFFECTSETHIDDENNODE"};
constexpr std::string_view kMover = "ENABLEPLATFORMNODE";
// Switches that a script may undo a moment later: a flash, or a message on a screen.
constexpr std::string_view kSwitchClasses[] = {"ENABLECOMPONENTNODE", "SETLIGHTINTENSITYNODE", "SETLIGHTCOLORNODE"};
constexpr std::string_view kSharedWrites[] = {"R15NETSETINT", "R15NETSETREAL", "R15NETSETFLAG", "R15NETSETSYMBOL"};
constexpr std::string_view kSharedReads[] = {"R15NETINT", "R15NETREAL", "R15NETFLAG", "R15NETSYMBOL"};
constexpr std::string_view kLocalSends[] = {"SENDEVENTNODE", "SENDEVENTGLOBALNODE"};
constexpr std::string_view kNetworkSend = "R15NETSENDEVENTNODE";
constexpr std::string_view kRandomDelay = "RANDOMDELAYNODE";

bool same_class(std::string_view type, std::string_view upper_class) {
    return type.size() == upper_class.size() &&
           std::ranges::equal(type, upper_class, [](char a, char b) { return std::toupper(static_cast<unsigned char>(a)) == b; });
}

bool in_classes(std::string_view type, std::span<const std::string_view> classes) {
    return std::ranges::any_of(classes, [&](std::string_view c) { return same_class(type, c); });
}

// event_roles.tsv: hash (column 3) -> name (column 4), every table.
std::unordered_map<u64, std::string> event_names(std::string_view tsv) {
    std::unordered_map<u64, std::string> out;
    while (!tsv.empty()) {
        const std::size_t end = tsv.find('\n');
        std::string_view line = tsv.substr(0, end);
        tsv = end == std::string_view::npos ? std::string_view{} : tsv.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::string_view cols[4];
        std::size_t n = 0;
        for (std::size_t at = 0; n < 4 && at <= line.size();) {
            const std::size_t tab = line.find('\t', at);
            cols[n++] = line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at);
            if (tab == std::string_view::npos) break;
            at = tab + 1;
        }
        if (n < 4 || !cols[2].starts_with("0x")) continue;
        u64 hash = 0;
        const std::string_view hex = cols[2].substr(2);
        if (std::from_chars(hex.data(), hex.data() + hex.size(), hash, 16).ec == std::errc{}) out.try_emplace(hash, cols[3]);
    }
    return out;
}

bool press_event_name(std::string_view name) {
    return name.find("button") != std::string_view::npos || name.find("press") != std::string_view::npos ||
           name.find("zone") != std::string_view::npos;
}

u64 variable_key(const AuthoredGraph& g, std::string_view name) {
    for (const script::GraphVariable& v : g.variables) {
        if (v.name == name) return v.hash != 0 ? v.hash : static_cast<u64>(rad_hash(name));
    }
    return static_cast<u64>(rad_hash(name));
}

// The literal target of a move: the first Actor literal naming an object this level places.
MoveUse move_of(const GraphNode& n) {
    MoveUse m;
    for (const auto& [port, lit] : n.literals) {
        if (lit.type != script::PinType::Actor) continue;
        if (lit.bits != 0 && lit.bits != script::kMissingActor && lit.bits <= 0xFFFFFFFFull && !lit.external && !lit.game_none) {
            m.target = static_cast<ActorId>(static_cast<u32>(lit.bits));
            m.literal = true;
        }
        break;
    }
    return m;
}

struct GraphIndex {
    std::unordered_map<u32, std::size_t>         slot;       // node id -> index into g.nodes
    std::vector<std::vector<std::pair<u32, u32>>> out;       // by slot: (exit, to slot)
    std::vector<bool>                            has_in;     // an exec or play link arrives
    std::vector<u16>                             effects;
    std::vector<std::vector<u64>>                reads;      // variables each node reads, wired value nodes included
};

GraphIndex index_graph(const AuthoredGraph& g, std::string_view family, std::string_view roles_tsv) {
    GraphIndex ix;
    const std::size_t n = g.nodes.size();
    ix.slot.reserve(n);
    for (std::size_t i = 0; i < n; ++i) ix.slot.emplace(g.nodes[i].id, i);
    ix.out.resize(n);
    ix.has_in.assign(n, false);
    std::vector<bool> in_flow(n, false);
    const auto link = [&](u32 from, u32 exit, u32 to) {
        const auto f = ix.slot.find(from);
        const auto t = ix.slot.find(to);
        if (f == ix.slot.end() || t == ix.slot.end()) return;
        ix.out[f->second].push_back({exit, static_cast<u32>(t->second)});
        ix.has_in[t->second] = true;
        in_flow[f->second] = in_flow[t->second] = true;
    };
    for (const script::ExecLink& l : g.links) link(l.from, l.exit, l.to);
    for (const script::PlayLink& p : g.plays) link(p.from, ~0u, p.to);

    std::vector<std::vector<u64>> direct(n);
    for (const script::VariableRead& r : g.reads) {
        if (const auto s = ix.slot.find(r.node); s != ix.slot.end()) direct[s->second].push_back(variable_key(g, r.variable));
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (g.nodes[i].type == script::kGetVariableType && !g.nodes[i].variable.empty()) direct[i].push_back(variable_key(g, g.nodes[i].variable));
    }
    std::vector<std::vector<std::size_t>> inputs(n);
    for (const script::DataLink& d : g.data) {
        const auto f = ix.slot.find(d.from);
        const auto t = ix.slot.find(d.to);
        if (f != ix.slot.end() && t != ix.slot.end()) inputs[t->second].push_back(f->second);
    }
    // A value node's reads belong to whichever flow node its output feeds, so they are folded upstream once.
    enum : u8 { kTodo, kBusy, kDone };
    std::vector<u8> state(n, kTodo);
    ix.reads.resize(n);
    const auto fold = [&](auto& self, std::size_t i) -> const std::vector<u64>& {
        if (state[i] != kTodo) return ix.reads[i];
        state[i] = kBusy;
        std::vector<u64> got = direct[i];
        for (const std::size_t from : inputs[i]) {
            if (in_flow[from]) continue;
            const std::vector<u64>& up = self(self, from);
            got.insert(got.end(), up.begin(), up.end());
        }
        std::ranges::sort(got);
        got.erase(std::unique(got.begin(), got.end()), got.end());
        ix.reads[i] = std::move(got);
        state[i] = kDone;
        return ix.reads[i];
    };
    for (std::size_t i = 0; i < n; ++i) fold(fold, i);

    std::unordered_set<u32> authority;
    for (const u32 id : gamemode::authority_sends(g, family, roles_tsv)) authority.insert(id);
    ix.effects.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const GraphNode& node = g.nodes[i];
        u16 e = 0;
        if (authority.contains(node.id)) e |= kAuthority;
        if (gamemode::is_display_node(node)) e |= kScreen;
        if (in_classes(node.type, kMoveClasses)) e |= kMove;
        if (in_classes(node.type, kSoundClasses)) e |= kSound;
        else if ((e & kScreen) == 0 && script::only_shows(node.type)) e |= kShow;
        if (node.type == script::kSetVariableType && !node.variable.empty()) e |= kVarWrite;
        // A value node never runs on its own: its reads count where it is consumed.
        if (in_flow[i] && !ix.reads[i].empty()) e |= kVarRead;
        ix.effects[i] = e;
    }
    return ix;
}

// The Add menu's words for publishing a number: a networked set behind the gate, read back on every headset.
std::string publish_advice() {
    return "'" + script::palette_label("R15NetSetInt") + "' or '" + script::palette_label("R15NetSetReal") + "', read back with '" +
           script::palette_label("R15NetInt") + "' or '" + script::palette_label("R15NetReal") + "'";
}

// The thread's start as the Graph panel names it; the node id travels in NetFinding::node for Show me.
std::string entry_title(const GraphNode& n, const std::unordered_map<u64, std::string>& names, bool& press) {
    press = false;
    if (g_mutant == detail::SplitMutant::NodeIds) return n.type + " (node " + std::to_string(n.id) + ")";
    if (n.type != script::kOnEventType) return script::palette_label(n.type);
    std::string events;
    std::size_t unnamed = 0;
    for (const auto& [port, lit] : n.literals) {
        if (port != "event" && !port.starts_with("event.")) continue;
        const auto name = names.find(lit.bits);
        if (name == names.end()) {
            ++unnamed;
            continue;
        }
        if (press_event_name(name->second)) press = true;
        events += (events.empty() ? "" : ", ") + name->second;
    }
    if (unnamed > 0) {
        const std::string what = unnamed == 1 ? "an event with no name" : "events with no name";
        events += events.empty() ? "(" + what + ")" : ", " + what;
    }
    return "On Event " + (events.empty() ? std::string("(no event)") : events);
}

bool is_wired(const AuthoredGraph& g, u32 node, std::string_view port) {
    return std::ranges::any_of(g.data, [&](const script::DataLink& d) { return d.to == node && d.in_port == port; }) ||
           std::ranges::any_of(g.reads, [&](const script::VariableRead& r) { return r.node == node && r.port == port; });
}

// The name an event send or a shared value write carries, when it is typed in rather than wired.
std::optional<u64> typed_name(const AuthoredGraph& g, const GraphNode& n) {
    const auto name = n.literals.find("name");
    if (name == n.literals.end() || name->second.bits == 0 || name->second.bits == ~0ull || is_wired(g, n.id, "name")) return std::nullopt;
    return name->second.bits;
}

std::vector<u64> listened_events(const GraphNode& n) {
    std::vector<u64> out;
    if (n.type != script::kOnEventType) return out;
    for (const auto& [port, lit] : n.literals) {
        if (port == "event" || port.starts_with("event.")) out.push_back(lit.bits);
    }
    return out;
}

bool moves_or_shows(const GraphNode& n) { return in_classes(n.type, kMoveClasses) || in_classes(n.type, kShowClasses); }

// Light, material, animation, effect or sound; a screen counts as a screen.
bool seen_or_heard(const GraphNode& n) { return in_classes(n.type, kSoundClasses) || (script::only_shows(n.type) && !gamemode::is_display_node(n)); }

bool players_notice(const model::Actor& actor) {
    static constexpr std::string_view kNoticed[] = {"ncaModel", "instancemodel", "StaticInstanceModel", "ParticleEffect", "ncaSound",
                                                    "AmbientSound", "CanvasUI", "SharedCanvasUI", "Decal", "billboard"};
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) {
        const codecs::ComponentSpaceKey* key = codecs::component_space_key(c.system);
        return key != nullptr && std::ranges::find(kNoticed, key->cs_name) != std::end(kNoticed);
    });
}

// The object a move or show node changes, when it is picked by hand, placed in this level and not synced by the game.
const model::Actor* unsynced_target(const AuthoredGraph& g, const GraphNode& n, const model::Document& doc) {
    const MoveUse m = move_of(n);
    if (!m.literal || is_wired(g, n.id, "actor")) return nullptr;
    const model::Actor* actor = model::find_actor(doc, m.target);
    return actor != nullptr && !model::physics::is_networked(*actor) ? actor : nullptr;
}

// Whether this switches a zone or goal of an object in this level: those work on the server, and nobody sees them.
bool switches_zone(const GraphNode& n, const model::Document& doc) {
    static constexpr std::string_view kZones[] = {"R15Trigger", "R15NetCaptureVolume", "R14NetRemoteVolumeQuery", "R14FlagBase"};
    const auto part = n.literals.find("component");
    if (!same_class(n.type, "ENABLECOMPONENTNODE") || part == n.literals.end()) return false;
    const MoveUse of = move_of(n);
    const model::Actor* actor = of.literal ? model::find_actor(doc, of.target) : nullptr;
    return actor != nullptr && std::ranges::any_of(actor->components, [&](const model::ComponentInstance& c) {
        const codecs::ComponentSpaceKey* key = codecs::component_space_key(c.system);
        return static_cast<u64>(c.instance_name) == part->second.bits && key != nullptr && std::ranges::find(kZones, key->cs_name) != std::end(kZones);
    });
}

// The object this step of `t` leaves changed, so that a player who joins later sees something else.
const model::Actor* leaves_changed(const AuthoredGraph& g, const ThreadSplit& t, const GraphNode& n, const model::Document& doc) {
    // The game tells a joiner where a loose object is, but not that a script switched it off.
    if (same_class(n.type, "ENABLEACTORNODE")) {
        const MoveUse of = move_of(n);
        return of.literal && !is_wired(g, n.id, "actor") ? model::find_actor(doc, of.target) : nullptr;
    }
    const bool switches = in_classes(n.type, kSwitchClasses);
    if (!switches && !moves_or_shows(n) && !same_class(n.type, kMover)) return nullptr;
    const model::Actor* a = unsynced_target(g, n, doc);
    if (a == nullptr || !switches) return a;
    const auto same_switch = [&](const FlowUse& f) { return g.nodes[f.slot].type == n.type && move_of(g.nodes[f.slot]).target == a->id; };
    return switches_zone(n, doc) || std::ranges::count_if(t.flow, same_switch) > 1 ? nullptr : a;
}

// The step that shows something in every player's game only if the value read at `slot` lets it: that node itself, or
// one that follows a single exit of a Branch or stands behind a Wait Until.
const GraphNode* shown_by(const AuthoredGraph& g, const ThreadSplit& t, std::size_t slot, const model::Document& doc) {
    const auto shows = [&](const GraphNode& n) {
        if (seen_or_heard(n)) return true;
        const model::Actor* a = moves_or_shows(n) ? unsynced_target(g, n, doc) : nullptr;
        return a != nullptr && players_notice(*a);
    };
    const GraphNode& decides = g.nodes[slot];
    if (shows(decides)) return &decides;
    const bool branch = same_class(decides.type, "BRANCH");
    if (!branch && !same_class(decides.type, "WAITUNTIL")) return nullptr;

    std::unordered_map<u32, const GraphNode*> ungated;
    for (const FlowUse& f : t.flow) {
        if (!f.gated) ungated.emplace(g.nodes[f.slot].id, &g.nodes[f.slot]);
    }
    std::unordered_map<u32, std::vector<u32>> next;
    for (const script::ExecLink& l : g.links) {
        if (l.from != decides.id) next[l.from].push_back(l.to);
    }
    const auto after = [&](u32 exit) {
        std::set<u32> seen;
        std::vector<u32> frontier;
        for (const script::ExecLink& l : g.links) {
            if (l.from == decides.id && l.exit == exit) frontier.push_back(l.to);
        }
        while (!frontier.empty()) {
            const u32 at = frontier.back();
            frontier.pop_back();
            if (!ungated.contains(at) || !seen.insert(at).second) continue;
            if (const auto more = next.find(at); more != next.end()) frontier.insert(frontier.end(), more->second.begin(), more->second.end());
        }
        return seen;
    };
    const std::set<u32> first = after(0), second = branch ? after(1) : std::set<u32>{};
    for (const auto& [here, other] : {std::pair{&first, &second}, std::pair{&second, &first}}) {
        for (const u32 id : *here) {
            if (!other->contains(id) && shows(*ungated.at(id))) return ungated.at(id);
        }
    }
    return nullptr;
}

struct SplitGraph {
    const gamemode::HostGraph* host{};
    std::vector<ThreadSplit>   threads;
};

// How the graphs of one level send each event. An event is host-only when no send of it is ungated or networked.
struct EventReach {
    std::unordered_set<u64> everywhere;   // an ungated local send, or a networked one
    std::unordered_set<u64> networked;
    std::unordered_set<u64> local;        // an ungated local send
    std::unordered_set<u64> shown;        // an On Event of it shows, plays or moves something on every machine
};

EventReach event_reach(std::span<const SplitGraph> graphs) {
    EventReach reach;
    for (const SplitGraph& s : graphs) {
        const AuthoredGraph& g = *s.host->graph;
        for (const ThreadSplit& t : s.threads) {
            bool shows = false;
            for (const FlowUse& f : t.flow) {
                const GraphNode& n = g.nodes[f.slot];
                if (!f.gated && (moves_or_shows(n) || seen_or_heard(n) || gamemode::is_display_node(n))) shows = true;
                const bool networked = same_class(n.type, kNetworkSend);
                if (!networked && (f.gated || !in_classes(n.type, kLocalSends))) continue;
                const std::optional<u64> event = typed_name(g, n);
                if (!event) continue;
                reach.everywhere.insert(*event);
                (networked ? reach.networked : reach.local).insert(*event);
            }
            if (!shows) continue;
            for (const u64 event : listened_events(g.nodes[t.entry_slot])) reach.shown.insert(event);
        }
    }
    return reach;
}

bool any_named(std::span<const u64> events, const model::Document& doc, std::initializer_list<std::string_view> words) {
    return std::ranges::any_of(events, [&](u64 event) {
        const std::string name = shown_symbol(event, &doc);
        return std::ranges::any_of(words, [&](std::string_view w) { return name.find(w) != std::string::npos; });
    });
}

// Whether something every machine does by itself follows the random wait at `slot`: a move, a show or a variable write.
bool random_changes_something(const AuthoredGraph& g, const ThreadSplit& t, std::size_t slot) {
    std::unordered_map<u32, std::vector<u32>> next;
    std::unordered_map<u32, const GraphNode*> ungated;
    for (const FlowUse& f : t.flow) {
        if (!f.gated) ungated.emplace(g.nodes[f.slot].id, &g.nodes[f.slot]);
    }
    for (const script::ExecLink& l : g.links) next[l.from].push_back(l.to);
    std::unordered_set<u32> seen;
    std::vector<u32> frontier = next[g.nodes[slot].id];
    while (!frontier.empty()) {
        const u32 at = frontier.back();
        frontier.pop_back();
        const auto node = ungated.find(at);
        if (node == ungated.end() || !seen.insert(at).second) continue;
        if (moves_or_shows(*node->second) || node->second->type == script::kSetVariableType) return true;
        frontier.insert(frontier.end(), next[at].begin(), next[at].end());
    }
    return false;
}

// The six findings that name the node which behaves differently from one player to the next.
void add_desync_findings(std::vector<NetFinding>& out, const SplitGraph& s, const EventReach& reach, const std::unordered_map<u64, std::string>& rules_events,
                         const model::Document& doc) {
    const AuthoredGraph& g = *s.host->graph;
    const std::string who = "'" + s.host->name + "': ";
    std::set<std::pair<std::string_view, u64>> said;
    const auto add = [&](std::string_view code, u64 subject, std::string message, u32 node) {
        if (said.emplace(code, subject).second) out.push_back({std::string(code), who + std::move(message), s.host->name, node});
    };
    const auto object = [](const model::Actor& a) { return "'" + shown_object_name(a) + "'"; };
    const bool reads_shared = std::ranges::any_of(g.nodes, [](const GraphNode& n) { return in_classes(n.type, kSharedReads); });

    std::unordered_set<ActorId> changed_without_network;
    const auto hears_network = [&](const ThreadSplit& t) {
        const std::vector<u64> events = listened_events(g.nodes[t.entry_slot]);
        const bool moves = std::ranges::any_of(t.flow, [&](const FlowUse& f) { return same_class(g.nodes[f.slot].type, kMover); });
        return !events.empty() && std::ranges::all_of(events, [&](u64 e) {
            return !reach.local.contains(e) && (reach.networked.contains(e) || (moves && any_named(std::span(&e, 1), doc, {"nevt_"})));
        });
    };
    // A thread that no event starts may still wait for one: for a variable that only such threads set.
    std::unordered_set<u64> told, set_otherwise;
    for (const ThreadSplit& t : s.threads) {
        const bool heard = hears_network(t);
        for (const VarUse& w : t.writes) {
            if (!w.gated) (heard ? told : set_otherwise).insert(w.name);
        }
    }
    const auto only_from_network = [&](const ThreadSplit& t) {
        if (!listened_events(g.nodes[t.entry_slot]).empty()) return hears_network(t);
        return std::ranges::any_of(t.reads, [&](const VarUse& r) { return !r.gated && told.contains(r.name) && !set_otherwise.contains(r.name); });
    };
    for (const ThreadSplit& t : s.threads) {
        if (only_from_network(t)) continue;
        for (const FlowUse& f : t.flow) {
            if (const model::Actor* a = f.gated ? nullptr : leaves_changed(g, t, g.nodes[f.slot], doc)) changed_without_network.insert(a->id);
        }
    }

    for (const ThreadSplit& t : s.threads) {
        const std::vector<u64> events = listened_events(g.nodes[t.entry_slot]);
        const bool from_network = only_from_network(t);
        const bool tells_others = std::ranges::any_of(t.flow, [&](const FlowUse& f) { return !f.gated && same_class(g.nodes[f.slot].type, kNetworkSend); });
        for (const FlowUse& f : t.flow) {
            const GraphNode& n = g.nodes[f.slot];
            if (f.gated && in_classes(n.type, kMoveClasses)) {
                if (const model::Actor* a = unsynced_target(g, n, doc)) {
                    add("NET.GRAPH.MOVE_HOST_ONLY", static_cast<u64>(a->id),
                        object(*a) + " moves only on the server, so on a game server no player sees it move. You do see it in Play, because your game is "
                                     "the server there. Behind the server check, send an event to everyone, and move it when that event arrives.",
                        n.id);
                }
            } else if (f.gated && (seen_or_heard(n) || in_classes(n.type, kShowClasses))) {
                const model::Actor* a = seen_or_heard(n) ? nullptr : unsynced_target(g, n, doc);
                if (seen_or_heard(n) || (a != nullptr && players_notice(*a))) {
                    add("NET.GRAPH.SHOW_HOST_ONLY", t.entry,
                        "'" + script::palette_label(n.type) + "' runs only on the server, so on a game server no player sees or hears it. You do in Play, "
                            "because your game is the server there. Behind the server check, send an event to everyone, and do this when that event arrives.",
                        n.id);
                }
            }
            if (f.gated && same_class(n.type, "R15NETENABLEFRIENDLYFIRENODE")) {
                add("NET.GRAPH.FRIENDLY_FIRE_HOST_ONLY", t.entry,
                    "'" + script::palette_label(n.type) + "' runs only on the server, so on a game server it changes nothing for the players: each player's "
                        "game sets it for itself. Put it before the server check.",
                    n.id);
            }
            if (f.gated && in_classes(n.type, kLocalSends)) {
                const std::optional<u64> event = typed_name(g, n);
                if (event && !rules_events.contains(*event) && !reach.everywhere.contains(*event) && reach.shown.contains(*event)) {
                    add("NET.GRAPH.EVENT_HOST_ONLY", *event,
                        "'" + shown_symbol(*event, &doc) + "' stays on the host, so other players never get it. Send it with '" +
                            script::palette_label("R15NetSendEventNode") + "' instead.",
                        n.id);
                }
            }
            if (same_class(n.type, kNetworkSend) && !script::has_receiver(g, n)) {
                add("NET.GRAPH.NO_RECEIVER", n.id,
                    "'" + script::palette_label(n.type) + "' doesn't say who gets the event: its input 'peer' is empty. In the game it then reaches "
                        "nobody in particular, and the server's own scripts never hear it. Add '" + script::palette_label("R15NetPeerExpression") +
                        "' and connect its 'selfandallpeers' to 'peer': then all players and the server's scripts hear it.",
                    n.id);
            }
            if (f.gated) continue;
            if (!tells_others && in_classes(n.type, kSharedWrites) &&
                (t.press_entry || any_named(events, doc, {"button", "press", "touch"}))) {
                const auto local = n.literals.find("localvars");
                const bool shared = (local == n.literals.end() || local->second.bits == 0) && !is_wired(g, n.id, "localvars");
                const std::optional<u64> value = typed_name(g, n);
                if (shared && value) {
                    add("NET.GRAPH.CLIENT_WRITE", *value,
                        "Only the host can change '" + shown_symbol(*value, &doc) + "'. When " + t.entry_title +
                            " runs for another player, the value stays the same. Send an event to the host, and change the value there.",
                        n.id);
                }
            }
            if (same_class(n.type, kRandomDelay) && random_changes_something(g, t, f.slot)) {
                add("NET.GRAPH.RANDOM_EVERYWHERE", n.id,
                    "Each player gets a different random wait from '" + script::palette_label(n.type) +
                        "', so what follows happens at a different time for each of them. Let the host pick it: put it behind the server check, then "
                        "send an event to everyone.",
                    n.id);
            }
            if (from_network && !reads_shared) {
                const model::Actor* a = leaves_changed(g, t, n, doc);
                if (a != nullptr && !changed_without_network.contains(a->id)) {
                    add("NET.GRAPH.LATE_JOIN", static_cast<u64>(a->id),
                        "Players who join later will see " + object(*a) + " as it was at the start, because they missed the event that changes it. Keep the "
                            "state in a shared value and read it at start." +
                            (same_class(n.type, kMover) ? " A door or mover made with this version does this by itself: set this one up again." : ""),
                        n.id);
                }
            }
        }
    }
}

}  // namespace

std::vector<ThreadSplit> thread_split(const AuthoredGraph& g, std::string_view family, std::string_view roles_tsv) {
    std::vector<ThreadSplit> out;
    const GraphIndex ix = index_graph(g, family, roles_tsv);
    std::unordered_map<std::size_t, u32> gates;   // slot -> server exit
    for (const auto& [id, exit] : gamemode::server_exit_map(g)) {
        if (const auto s = ix.slot.find(id); s != ix.slot.end()) gates.emplace(s->second, exit);
    }
    const std::unordered_map<u64, std::string> names = event_names(roles_tsv);

    const std::size_t n = g.nodes.size();
    std::vector<u32> seen_all(n, 0), seen_ungated(n, 0);
    std::vector<std::size_t> frontier, reached;
    u32 stamp = 0;
    const auto walk = [&](std::size_t root, std::vector<u32>& seen, bool stop_at_gate) {
        reached.clear();
        frontier.assign(1, root);
        seen[root] = stamp;
        while (!frontier.empty()) {
            const std::size_t at = frontier.back();
            frontier.pop_back();
            reached.push_back(at);
            const auto gate = stop_at_gate ? gates.find(at) : gates.end();
            for (const auto& [exit, to] : ix.out[at]) {
                if (gate != gates.end() && gate->second == exit) continue;
                if (seen[to] != stamp) {
                    seen[to] = stamp;
                    frontier.push_back(to);
                }
            }
        }
    };

    for (std::size_t root = 0; root < n; ++root) {
        if (ix.has_in[root] || (ix.out[root].empty() && ix.effects[root] == 0)) continue;
        ++stamp;
        walk(root, seen_ungated, true);
        walk(root, seen_all, false);
        const bool thread_has_gate = std::ranges::any_of(reached, [&](std::size_t i) { return seen_ungated[i] != stamp; });

        ThreadSplit t;
        t.entry = g.nodes[root].id;
        t.entry_slot = root;
        t.entry_title = entry_title(g.nodes[root], names, t.press_entry);
        std::ranges::sort(reached);
        for (const std::size_t i : reached) {
            bool gated = seen_ungated[i] != stamp;
            if (g_mutant == detail::SplitMutant::PerThread) gated = thread_has_gate;
            t.flow.push_back({i, gated});
            const u16 e = ix.effects[i];
            if (e == 0) continue;
            (gated ? t.host_effects : t.every_effects) |= e;
            if (g_mutant == detail::SplitMutant::IgnoreGate && gated && (e & kAuthority)) t.every_effects |= kAuthority;
            const GraphNode& node = g.nodes[i];
            if (e & kVarWrite) t.writes.push_back({variable_key(g, node.variable), gated, false, i});
            if (e & kVarRead) {
                for (const u64 v : ix.reads[i]) t.reads.push_back({v, gated, (e & kScreen) != 0, i});
            }
            if (e & kMove) {
                MoveUse m = move_of(node);
                m.gated = gated;
                t.moves.push_back(m);
            }
        }
        out.push_back(std::move(t));
    }
    return out;
}

std::string effect_names(u16 effects) {
    static constexpr std::pair<u16, std::string_view> kNames[] = {
        {kAuthority, "requests"}, {kScreen, "screen"}, {kMove, "moves"}, {kSound, "sound"}, {kShow, "shows"}, {kVarWrite, "sets variables"}, {kVarRead, "reads variables"}};
    std::string out;
    for (const auto& [bit, name] : kNames) {
        if (effects & bit) out += (out.empty() ? "" : ", ") + std::string(name);
    }
    return out.empty() ? "nothing" : out;
}

std::vector<NetFinding> graph_net_findings(std::span<const gamemode::HostGraph> graphs, const model::Document& doc, std::string_view family,
                                           std::string_view roles_tsv) {
    std::vector<NetFinding> out;
    std::vector<SplitGraph> split;
    for (const gamemode::HostGraph& h : graphs) {
        if (h.graph != nullptr) split.push_back({&h, thread_split(*h.graph, family, roles_tsv)});
    }
    const EventReach reach = event_reach(split);
    const std::unordered_map<u64, std::string> rules_events = event_names(roles_tsv);
    for (const SplitGraph& s : split) {
        const gamemode::HostGraph& h = *s.host;
        const AuthoredGraph& g = *h.graph;
        const std::vector<ThreadSplit>& threads = s.threads;
        const auto add = [&](std::string code, std::string message, u32 node) { out.push_back({std::move(code), std::move(message), h.name, node}); };
        const std::string who = "'" + h.name + "': ";

        std::unordered_map<u64, std::string> var_names;
        const auto name_of = [&](std::string_view name) { var_names.try_emplace(variable_key(g, name), name); };
        for (const script::GraphVariable& v : g.variables) name_of(v.name);
        for (const GraphNode& n : g.nodes) {
            if (!n.variable.empty()) name_of(n.variable);
        }
        for (const script::VariableRead& r : g.reads) name_of(r.variable);
        struct Writes { bool gated{}, ungated{}; };
        std::unordered_map<u64, Writes> writes;
        std::vector<u64> written;
        for (const ThreadSplit& t : threads) {
            for (const VarUse& w : t.writes) {
                Writes& seen = writes[w.name];
                if (!seen.gated && !seen.ungated) written.push_back(w.name);
                (w.gated ? seen.gated : seen.ungated) = true;
            }
        }
        for (const u64 v : written) {
            const Writes& w = writes.at(v);
            if (w.gated == w.ungated) continue;
            bool warned = false;
            const std::string var = var_names.contains(v) ? "'" + var_names.at(v) + "'" : std::string("a variable with no name");
            for (const ThreadSplit& t : threads) {
                const bool host_set = w.gated;
                const bool shows = host_set ? (t.every_effects & kScreen) != 0 : (t.host_effects & kAuthority) != 0;
                // Host-set: only a read that feeds an every-headset screen shows the stale copy.
                const auto stale_read = [&](const VarUse& r) { return r.name == v && r.gated != host_set && (!host_set || r.feeds_screen); };
                if (!shows || std::ranges::none_of(t.reads, stale_read)) continue;
                if (host_set) {
                    add("NET.GRAPH.UNSYNCED_READ",
                        who + var + " is set only on the host (behind the server check), but " + t.entry_title +
                            " shows it on every headset, so the other players see its starting value. Publish it: set a networked value "
                            "behind the server check (" + publish_advice() + "), as the 'Team score on a screen' pattern does.",
                        t.entry);
                } else {
                    add("NET.GRAPH.UNSYNCED_READ",
                        who + var + " is set on every headset, but " + t.entry_title +
                            " reads it behind the server check to ask the rules to act, so only the host's copy counts and the other "
                            "players' copies can differ. Set it behind the server check too, or publish it (" + publish_advice() + ").",
                        t.entry);
                }
                warned = true;
                break;
            }
            if (!w.gated || warned) continue;
            const GraphNode* shown = nullptr;
            for (const ThreadSplit& t : threads) {
                for (const VarUse& r : t.reads) {
                    if (shown == nullptr && r.name == v && !r.gated) shown = shown_by(g, t, r.slot, doc);
                }
            }
            if (shown != nullptr) {
                add("NET.GRAPH.UNSYNCED_READ",
                    who + var + " is set only on the server, but '" + script::palette_label(shown->type) +
                        "' depends on it in every player's game, where it keeps its starting value. Publish it: set a networked value behind the "
                        "server check (" + publish_advice() + ").",
                    shown->id);
            }
        }
        const auto changes_screen = [&](const FlowUse& f) {
            return f.gated && gamemode::is_display_node(g.nodes[f.slot]) && !switches_zone(g.nodes[f.slot], doc);
        };
        for (const ThreadSplit& t : threads) {
            if (std::ranges::any_of(t.flow, changes_screen)) {
                add("NET.GRAPH.DISPLAY_HOST_ONLY",
                    who + t.entry_title + " changes a screen behind the server check, so on a game server no player sees it. Put the screen write "
                          "before the server check, or on its own On Start.",
                    t.entry);
            }
            for (const MoveUse& m : t.moves) {
                if (m.gated || !m.literal) continue;
                const model::Actor* actor = model::find_actor(doc, m.target);
                if (actor == nullptr || !model::physics::is_networked(*actor)) continue;
                add("NET.GRAPH.MOVE_EVERY_MACHINE",
                    who + t.entry_title + " moves '" + shown_object_name(*actor) + "' on every headset, but it is a networked physics object, so each "
                          "player's machine fights the host's copy. Move it behind the server check.",
                    t.entry);
            }
            if (t.press_entry && t.host_effects != 0 && (t.every_effects & kScreen) == 0) {
                add("NET.GRAPH.PRESS_HOST_ONLY",
                    who + t.entry_title + " acts only behind the server check and shows nothing on the presser's headset, so only the "
                          "host's press counts until the two-player test confirms another player's press reaches the host.",
                    t.entry);
            }
        }
        add_desync_findings(out, s, reach, rules_events, doc);
    }
    return out;
}

Severity finding_severity(std::string_view code) noexcept {
    return code == "NET.GRAPH.PRESS_HOST_ONLY" || code == "NET.GRAPH.LATE_JOIN" ? Severity::Info : Severity::Warning;
}

void detail::set_split_mutant(SplitMutant m) noexcept { g_mutant = m; }

}  // namespace echo::ui::net
