// What a trigger zone does. Each choice is one small run of steps in the zone's own script, attached where the map's other
// level scripts run; a door is the mover script every other door uses.
#include <ui/zone_actions.hpp>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <ranges>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/published_values.hpp>
#include <ui/controller.hpp>
#include <ui/door_opening.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/inspect.hpp>
#include <ui/preflight.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

namespace echo::ui::zones {
namespace {

using script::AuthoredGraph;
using script::GraphNode;
using script::PinType;
using GraphPtr = std::shared_ptr<const AuthoredGraph>;

constexpr std::string_view kPointsValue = "points";   // the value the Zone points mode counts and shows
constexpr f32              kDoorSeconds = 0.8f;
constexpr f32              kRowHeight = 260.f;

CsNameHash trigger_system() {
    static const CsNameHash system = codecs::system_of_type("CEventCRWin10");
    return system;
}
CsNameHash moving_model() {
    static const CsNameHash system = codecs::system_of_type("CInstanceModelCRWin10");
    return system;
}
CsNameHash static_model() {
    static const CsNameHash system = codecs::system_of_type("CStaticInstanceModelCRWin10");
    return system;
}

const model::ComponentInstance* row_of(const model::Actor& actor, CsNameHash system) {
    const auto at = std::ranges::find(actor.components, system, &model::ComponentInstance::system);
    return at != actor.components.end() ? &*at : nullptr;
}

std::vector<Diagnostic> refuse(std::string why) { return {Diagnostic{Severity::Blocking, "ZONE.ACTION", std::move(why), {}, {}}}; }
template <class Answer>
std::vector<Diagnostic> why(const Answer& answer) {
    return {answer.diagnostics().begin(), answer.diagnostics().end()};
}

script::Literal literal(PinType type, u64 bits) {
    script::Literal out;
    out.type = type;
    out.bits = bits;
    return out;
}
script::Literal real(f32 v) {
    u32 bits{};
    std::memcpy(&bits, &v, sizeof bits);
    return literal(PinType::Real, bits);
}
f32 real_of(const script::Literal& v) {
    const u32 bits = static_cast<u32>(v.bits);
    f32       out{};
    std::memcpy(&out, &bits, sizeof out);
    return out;
}

// ---- The zone's two events

constexpr const char* event_field(When when) { return when == When::Enter ? "enterevent" : "exitevent"; }

// 0: none set.
u64 zone_event(const model::Actor& zone, When when) {
    const model::ComponentInstance* row = row_of(zone, trigger_system());
    const std::optional<FieldId>    field = codecs::record_field_id(trigger_system(), event_field(when));
    if (row == nullptr || !field) return 0;
    for (const auto& [id, value] : row->fields) {
        const Symbol64* event = id == *field ? std::get_if<Symbol64>(&value.v) : nullptr;
        if (event != nullptr) return static_cast<u64>(*event) == inspect::kNoEvent ? 0 : static_cast<u64>(*event);
    }
    return 0;
}

bool sent_by_another_zone(const model::Document& doc, ActorId zone, u64 event) {
    return std::ranges::any_of(doc.actors, [&](const model::Actor& a) {
        return a.id != zone && (zone_event(a, When::Enter) == event || zone_event(a, When::Leave) == event);
    });
}

bool minted(const EditorController& c, u64 event) {
    const script::EventRef* known = c.session().project_events().find(event);
    return known != nullptr && known->map_scoped;
}

// ---- Reading scripts

bool hears(const GraphNode& node, u64 event) {
    if (event == 0 || node.type != script::kOnEventType || !node.literals.contains("event")) return false;
    for (std::size_t k = 0; k < script::event_count(node); ++k) {
        const auto held = node.literals.find(script::listener_literal("event", k));
        if (held != node.literals.end() && held->second.bits == event) return true;
    }
    return false;
}

const script::Literal* value_of(const GraphNode& node, std::string_view port) {
    const auto at = node.literals.find(std::string(port));
    return at != node.literals.end() ? &at->second : nullptr;
}

// Some steps name an object by its place in the map, some by its node id.
std::optional<ActorId> object_of(const model::Document& doc, const GraphNode& node, std::string_view port) {
    const script::Literal* held = value_of(node, port);
    if (held == nullptr) return std::nullopt;
    if (held->type == PinType::Actor) {
        const model::Actor* actor = script::referenced_actor(doc, *held);
        return actor != nullptr ? std::optional(actor->id) : std::nullopt;
    }
    const auto at = std::ranges::find(doc.actors, static_cast<ActorNameHash>(held->bits), &model::Actor::nodeid);
    return at != doc.actors.end() ? std::optional(at->id) : std::nullopt;
}

// The steps `start` runs, in order, itself first.
std::vector<u32> run_from(const AuthoredGraph& graph, u32 start) {
    std::vector<u32> out{start};
    for (std::size_t i = 0; i < out.size(); ++i) {
        for (const script::ExecLink& link : graph.links) {
            if (link.from == out[i] && std::ranges::find(out, link.to) == out.end()) out.push_back(link.to);
        }
    }
    return out;
}

// It only brings a player who joins later up to date with what an event did.
bool catches_up(const AuthoredGraph& graph, const GraphNode& node) {
    return node.type == script::kOnStartType && std::ranges::any_of(run_from(graph, node.id), [&](u32 id) { return script::waits_for_kept_state(graph, id); });
}

bool starts_by_itself(const AuthoredGraph& graph, const GraphNode& node) {
    const bool begins = node.type == script::kOnEventType || node.type == script::kOnStartType || node.type == script::kOnInitializeType
                     || node.type == script::kOnRunType;
    return begins && std::ranges::find(graph.links, node.id, &script::ExecLink::to) == graph.links.end() && !catches_up(graph, node);
}

// The value names the steps in `run` write, or only those they count up.
std::vector<u64> names_written(const AuthoredGraph& graph, std::span<const u32> run, bool counted) {
    std::vector<u64> out;
    for (const u32 id : run) {
        const GraphNode& node = *graph.node(id);
        if (node.type != "R15NetSetInt" || script::keeps_state(node)) continue;
        const bool fed = std::ranges::any_of(graph.data, [&](const script::DataLink& wire) { return wire.to == id && wire.in_port == "value"; });
        if (const script::Literal* name = value_of(node, "name"); name != nullptr && (fed || !counted)) out.push_back(name->bits);
    }
    return out;
}

// The steps that set the points in `mine` back to 0, unless another counter of the script still needs them.
void take_resets(const AuthoredGraph& graph, std::vector<u32>& mine) {
    std::vector<u32> others;
    for (const GraphNode& node : graph.nodes) {
        if (std::ranges::find(mine, node.id) == mine.end()) others.push_back(node.id);
    }
    const std::vector<u64> lost = names_written(graph, mine, true), kept = names_written(graph, others, true);
    for (const GraphNode& node : graph.nodes) {
        if (node.type != script::kOnEventType || std::ranges::find(mine, node.id) != mine.end()) continue;
        const std::vector<u32> run = run_from(graph, node.id);
        const std::vector<u64> written = names_written(graph, run, false);
        const auto             only_lost = [&](u64 name) {
            return std::ranges::find(lost, name) != lost.end() && std::ranges::find(kept, name) == kept.end();
        };
        if (written.empty() || !std::ranges::all_of(written, only_lost)) continue;
        for (const u32 id : run) {
            if (std::ranges::find(mine, id) == mine.end()) mine.push_back(id);
        }
    }
}

// What only `start` uses: its steps, less those another start also runs, and the values that feed nothing else.
std::vector<u32> owned_by(const AuthoredGraph& graph, u32 start) {
    std::vector<u32> mine = run_from(graph, start);
    for (const GraphNode& node : graph.nodes) {
        if (node.id == start || !starts_by_itself(graph, node)) continue;
        for (const u32 shared : run_from(graph, node.id)) std::erase(mine, shared);
    }
    for (const GraphNode& node : graph.nodes) {
        if (!catches_up(graph, node)) continue;
        const std::vector<u32> run = run_from(graph, node.id);
        const auto             is_mine = [&](u32 id) { return std::ranges::find(mine, id) != mine.end(); };
        if (std::ranges::none_of(run, is_mine)) continue;
        for (const u32 id : run) {
            if (!is_mine(id)) mine.push_back(id);
        }
    }
    take_resets(graph, mine);
    for (std::size_t i = 0; i < mine.size(); ++i) {
        for (const script::DataLink& wire : graph.data) {
            if (wire.to != mine[i] || std::ranges::find(mine, wire.from) != mine.end()) continue;
            const bool elsewhere = std::ranges::any_of(graph.data, [&](const script::DataLink& other) {
                return other.from == wire.from && std::ranges::find(mine, other.to) == mine.end();
            });
            if (!elsewhere) mine.push_back(wire.from);
        }
    }
    return mine;
}

bool is_on(const GraphNode& node) {
    const script::Literal* enable = value_of(node, "enable");
    return enable != nullptr && enable->bits != 0;
}

// The step that slides a counted door open: it hangs on the count, not on the zone's event.
const GraphNode* slides_open(const AuthoredGraph& graph) {
    const auto at = std::ranges::find_if(graph.nodes, [](const GraphNode& node) {
        const script::Literal* row = value_of(node, "component");
        return node.type == "EnablePlatformNode" && is_on(node) && row != nullptr && row->bits == static_cast<u64>(kMoverOpen);
    });
    return at != graph.nodes.end() ? &*at : nullptr;
}

// nullopt: the closing half of a door, which its opening half stands for.
std::optional<Action> read_action(const model::Document& doc, const AuthoredGraph& graph, u32 start) {
    Action out{.does = Does::OwnScript};
    if (const NearStep step = near_step(graph, start); step != NearStep::None && slides_open(graph) != nullptr) {
        if (step == NearStep::Goes) return std::nullopt;
        out.does = Does::OpenDoor;
        out.object = object_of(doc, *slides_open(graph), "actor");
        return out;
    }
    for (const u32 id : run_from(graph, start)) {
        const GraphNode& node = *graph.node(id);
        if (node.type == "EnablePlatformNode" && is_on(node)) {
            const script::Literal* row = value_of(node, "component");
            if (row == nullptr) return out;
            if (row->bits == static_cast<u64>(kMoverClose)) return std::nullopt;
            out.does = Does::OpenDoor;
            out.object = object_of(doc, node, "actor");
            return out;
        }
        if (node.type == "SetText2Node") {
            out.does = Does::Message;
            out.object = object_of(doc, node, "actorname");
            if (const script::Literal* v = value_of(node, "text")) out.text = v->text;
            if (const script::Literal* v = value_of(node, "componentname")) out.component = script::ScreenKey::of_symbol(v->bits);
            if (const script::Literal* v = value_of(node, "uiitemname")) out.element = script::ScreenKey::of_symbol(v->bits);
            return out;
        }
        if (node.type == "EnableComponentNode") {
            out.does = is_on(node) ? Does::Show : Does::Hide;
            out.object = object_of(doc, node, "actor");
            return out;
        }
        if (node.type == "WwiseEvent2DNode") {
            out.does = Does::PlaySound;
            if (const script::Literal* v = value_of(node, "soundname")) out.sound = static_cast<u32>(v->bits);
            return out;
        }
        if (node.type == "R15TeleportPlayerNode") {
            out.does = Does::Teleport;
            const auto axis = [&](const char* port) {
                const script::Literal* v = value_of(node, port);
                return v != nullptr ? real_of(*v) : 0.f;
            };
            out.to = {axis("position.x"), axis("position.y"), axis("position.z")};
            return out;
        }
        if (node.type == "R15NetSetInt" && !script::keeps_state(node)) {
            const script::Literal* name = value_of(node, "name");
            const auto             counts = [&](script::Team team) { return name != nullptr && name->bits == script::own_value_hash(kPointsValue, team); };
            if (!counts(script::Team::Blue) && !counts(script::Team::Orange)) return out;
            out.does = Does::Point;
            out.orange = counts(script::Team::Orange);
            return out;
        }
    }
    return out;
}

struct HeldScript {
    std::string name;
    ActorId     host{};
    GraphPtr    graph;
};

std::vector<HeldScript> scripts_in_map(const EditorController& c) {
    std::vector<HeldScript> out;
    const auto&             store = c.session().graphs();
    if (store == nullptr) return out;
    for (const script::Attached& row : script::attached_scripts(c.document(), *store, c.session().export_map_name())) {
        if (!row.graph || std::ranges::any_of(out, [&](const HeldScript& held) { return held.name == *row.graph; })) continue;
        if (GraphPtr graph = store->get(*row.graph)) out.push_back({*row.graph, row.actor, std::move(graph)});
    }
    return out;
}

// ---- Writing them. Every step below is part of the caller's BatchScope.

struct Tools {
    const script::StarterLibrary*       library{};
    const script::NodeCatalog*          catalog{};
    std::shared_ptr<script::GraphStore> store;
};

Result<Tools> tools_of(EditorController& c) {
    std::string because;
    Tools       out{gamemode::mode_starter_library(&because), script_catalog(), c.session().graphs()};   // no library without a catalog: its reason covers both
    if (out.library == nullptr || out.catalog == nullptr || out.store == nullptr) return refuse("Trigger zones can't be set up here: " + because);
    return out;
}

Status store_graph(EditorController& c, const Tools& tools, const std::string& name, GraphPtr after, const std::string& label) {
    return c.submit_command({std::make_unique<script::GraphEditCommand>(tools.store, name, tools.store->get(name), std::move(after), label),
                             persist::JournaledCommand{std::string(kGraphEditKind), {}}},
                            label);
}

Status attach(EditorController& c, const Tools& tools, const std::string& name, ActorId host, script::ScriptAttachCommand::Direction way,
              const std::string& label) {
    auto made = script::ScriptAttachCommand::make(c.document(), host, way, c.session().export_map_name(), name, tools.store->get(name)->instance);
    if (!made.has_value()) return Status(why(made));
    return c.submit_command({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}}, label);
}

Status add_graph(EditorController& c, const Tools& tools, const std::string& name, AuthoredGraph graph, const std::string& label) {
    const std::optional<ActorId> host = script::level_script_owner(c.document());
    if (!host) return Status(refuse(script::attach_unavailable(c.document())));
    if (Status stored = store_graph(c, tools, name, std::make_shared<const AuthoredGraph>(std::move(graph)), label); !stored.ok()) return stored;
    return attach(c, tools, name, *host, script::ScriptAttachCommand::Direction::Attach, label);
}

std::string free_name(const script::GraphStore& store, std::string_view base) {
    for (int n = 1;; ++n) {
        std::string name = std::string(base) + "_" + std::to_string(n);
        if (store.get(name) == nullptr) return name;
    }
}

// Replaces a script by what is left of it; one that nothing starts any more goes, and its place in the map with it.
Status keep_rest(EditorController& c, const Tools& tools, const HeldScript& held, AuthoredGraph rest, const std::string& label, bool& gone) {
    gone = std::ranges::none_of(rest.nodes, [&](const GraphNode& node) { return starts_by_itself(rest, node); });
    if (!gone) return store_graph(c, tools, held.name, std::make_shared<const AuthoredGraph>(std::move(rest)), label);
    if (Status off = attach(c, tools, held.name, held.host, script::ScriptAttachCommand::Direction::Detach, label); !off.ok()) return off;
    return store_graph(c, tools, held.name, nullptr, label);
}

Status set_zone_events(EditorController& c, ActorId zone, const std::map<When, u64>& events, const std::string& label) {
    const model::Actor*             actor = model::find_actor(c.document(), zone);
    const model::ComponentInstance* row = actor != nullptr ? row_of(*actor, trigger_system()) : nullptr;
    if (row == nullptr) return Status(refuse("That trigger zone is gone."));
    model::ComponentInstance next = *row;
    for (const auto& [when, event] : events) {
        const std::optional<FieldId> field = codecs::record_field_id(trigger_system(), event_field(when));
        const auto held = field ? std::ranges::find(next.fields, *field, &std::pair<FieldId, model::FieldValue>::first) : next.fields.end();
        if (held == next.fields.end()) return Status(refuse("That trigger zone can't tell when a player comes or goes."));
        held->second.v = Symbol64{event};
    }
    Result<persist::AuthoredCommand> step = persist::author_replace_component(c.document(), zone, std::move(next), label);
    if (!step.has_value()) return Status(why(step));
    return c.submit_command(std::move(step.value()), label);
}

// A copied zone sends the events of the zone it came from, so both do the same thing. The first change to either gives
// it events of its own and its own copy of the script.
Status split_scripts(EditorController& c, const Tools& tools, const std::map<u64, u64>& moved, const std::string& label) {
    for (const HeldScript& held : scripts_in_map(c)) {
        AuthoredGraph next = *held.graph;
        bool          any = false, only = true, door = false;
        for (const GraphNode& node : held.graph->nodes) {
            door = door || node.type == "EnablePlatformNode";
            if (node.type != script::kOnEventType) {
                only = only && !starts_by_itself(*held.graph, node);
                continue;
            }
            for (std::size_t k = 0; k < script::event_count(node); ++k) {
                const script::Literal* event = value_of(node, script::listener_literal("event", k));
                const bool             ours = event != nullptr && moved.contains(event->bits);
                any = any || ours;
                only = only && ours;
            }
        }
        if (!any) continue;
        // One script keeps a door's state, and the user's own script stays one: both hear the new events as well.
        const bool own_copy = (only || held.name.starts_with("zone_")) && !door;
        for (const GraphNode& node : held.graph->nodes) {
            for (std::size_t k = 0; node.type == script::kOnEventType && k < script::event_count(node); ++k) {
                const std::string      port = script::listener_literal("event", k);
                const script::Literal* event = value_of(node, port);
                const auto             to = event != nullptr ? moved.find(event->bits) : moved.end();
                if (to == moved.end()) continue;
                if (own_copy) {
                    next.node(node.id)->literals.at(port).bits = to->second;
                    continue;
                }
                script::Edit more = script::add_event(next, *tools.catalog, node.id);
                if (!more.graph) return Status(refuse(more.refusal));
                next = std::move(*more.graph);
                GraphNode& grown = *next.node(node.id);
                grown.literals[script::listener_literal("event", script::event_count(grown) - 1)] = literal(PinType::Symbol, to->second);
            }
        }
        const std::string name = own_copy ? free_name(*tools.store, "zone") : held.name;
        const Status written = own_copy ? add_graph(c, tools, name, std::move(next), label)
                                        : store_graph(c, tools, name, std::make_shared<const AuthoredGraph>(std::move(next)), label);
        if (!written.ok()) return written;
        // A copy of somebody else's script still waits for the user's yes.
        if (own_copy && tools.store->by_others(held.name)) tools.store->mark_by_others(name, {});
    }
    return {};
}

// A new event of the map for a zone, on record but not yet set on one.
Result<u64> new_zone_event(EditorController& c, When when) {
    const std::string map = c.session().export_map_name();
    for (int n = 1;; ++n) {
        const auto key = keys::map_scoped(map, "zone_" + std::to_string(n) + (when == When::Enter ? "_enter" : "_exit"));
        if (!key.has_value()) return why(key);
        const u64 event = static_cast<u64>(key.value().hash);
        if (c.session().project_events().find(event) != nullptr) continue;
        if (!c.session().add_project_event(key.value().name, event)) return refuse(c.session().project_events().last_refusal());
        return event;
    }
}

// Both events, set and the zone's own. An event the game itself gave the zone stays: the level's scripts wait for it.
Status own_events(EditorController& c, const Tools& tools, ActorId zone, const std::string& label) {
    const model::Actor* actor = model::find_actor(c.document(), zone);
    if (actor == nullptr || !is_trigger_zone(*actor)) return Status(refuse("That trigger zone is gone."));
    std::map<When, u64> fresh;
    std::map<u64, u64>  moved;
    for (const When when : {When::Enter, When::Leave}) {
        const u64 now = zone_event(*actor, when);
        if (now != 0 && !(minted(c, now) && sent_by_another_zone(c.document(), zone, now))) continue;
        const Result<u64> event = new_zone_event(c, when);
        if (!event.has_value()) return Status(why(event));
        fresh.emplace(when, event.value());
        if (now != 0) moved.emplace(now, event.value());
    }
    if (fresh.empty()) return {};
    if (Status set = set_zone_events(c, zone, fresh, label); !set.ok()) return set;
    return moved.empty() ? Status{} : split_scripts(c, tools, moved, label);
}

// ---- Show and hide

// Hiding switches the drawn model off and leaves the body solid, so the body is switched along with it.
script::Edit switch_solid(const AuthoredGraph& graph, const Tools& tools, const model::Actor& object, u32 after, bool on) {
    static const CsNameHash         kPhysics = codecs::system_of_type("CPhysicsCRWin10");
    const model::ComponentInstance* body = row_of(object, kPhysics);
    if (body == nullptr) return {graph, {}, true};
    const GraphNode* before = graph.node(after);
    script::Edit     out = script::add_node(graph, *tools.catalog, "EnableCollisionNode", before->x + 300.f, before->y);
    if (!out.graph) return out;
    const u32 id = out.graph->nodes.back().id;
    const std::pair<const char*, script::Literal> values[] = {
        {"actor", literal(PinType::Actor, static_cast<u32>(object.id))},
        {"model", literal(PinType::Symbol, static_cast<u64>(body->instance_name))},
        {"enable", literal(PinType::Bool, on)},
        {"statics", literal(PinType::Bool, 1)},
        {"dynamics", literal(PinType::Bool, 1)},
        {"affectqueries", literal(PinType::Bool, 1)},
    };
    for (const auto& [port, value] : values) out.graph->node(id)->literals[port] = value;
    out.graph->links.push_back({after, 0, id});
    return out;
}

Result<AuthoredGraph> with_pattern(EditorController& c, const Tools& tools, const AuthoredGraph& into, std::string_view pattern,
                                   std::span<const script::StarterArg> args, f32 y, std::vector<u32>* nodes = nullptr) {
    script::PatternInsert made = gamemode::gated_pattern(*tools.library, *tools.catalog, into, pattern, gamemode::request_family(c), args, 0.f, y);
    if (!made.edit.graph) return refuse(made.edit.refusal);
    made.edit.graph->comments = into.comments;   // its frame would outlive the steps when the choice is taken away
    if (nodes != nullptr) *nodes = std::move(made.nodes);
    return std::move(*made.edit.graph);
}

Result<AuthoredGraph> with_switch(EditorController& c, const Tools& tools, const AuthoredGraph& into, const model::Actor& object, bool show,
                                  u64 event, f32 y, bool at_start = false) {
    const script::StarterArg args[] = {{"event", literal(PinType::Symbol, event)}, {"object", literal(PinType::Actor, static_cast<u32>(object.id))}};
    std::vector<u32>         nodes;
    Result<AuthoredGraph>    made = with_pattern(c, tools, into, show ? "enable_on_event" : "disable_on_event", args, y, &nodes);
    if (!made.has_value()) return made;
    script::Edit solid = switch_solid(made.value(), tools, object, nodes[1], show);
    if (!solid.graph) return refuse(solid.refusal);
    if (at_start) {   // every game does it at its own start, so there is nothing to keep for a later player
        solid = script::remove_nodes(*solid.graph, std::span(nodes).subspan(2));
        if (!solid.graph) return refuse(solid.refusal);
        const script::ExecLink direct{nodes[0], 0, nodes[1]};
        if (std::ranges::find(solid.graph->links, direct) == solid.graph->links.end()) solid.graph->links.push_back(direct);
        GraphNode& start = *solid.graph->node(nodes[0]);
        start.type = std::string(script::kOnStartType);
        start.literals.clear();
    }
    return std::move(*solid.graph);
}

// What a zone shows has to be hidden until then. Hidden first: shown on entering, or shown on leaving and not hidden on
// entering. The steps that do it are made again after each change, so nothing stays hidden for a choice that is gone.
Status hide_until_shown(EditorController& c, const Tools& tools, ActorId zone, const std::string& name, const std::string& label) {
    const GraphPtr before = tools.store->get(name);
    if (before == nullptr) return {};
    const auto    entering = wired_actions(c, zone, When::Enter), leaving = wired_actions(c, zone, When::Leave);
    AuthoredGraph next = *before;
    for (const GraphNode& node : before->nodes) {
        if (node.type != script::kOnStartType) continue;
        const std::vector<u32> run = run_from(*before, node.id);
        const bool hides = run.size() >= 2 && before->node(run[1])->type == "EnableComponentNode" && !is_on(*before->node(run[1]));
        if (!hides) continue;
        script::Edit less = script::remove_nodes(next, run);
        if (!less.graph) return Status(refuse(less.refusal));
        next = std::move(*less.graph);
    }
    std::vector<ActorId> hidden;
    const auto           add = [&](const Wired& w) {
        if (w.action.does == Does::Show && w.action.object && w.graph == name && std::ranges::find(hidden, *w.action.object) == hidden.end())
            hidden.push_back(*w.action.object);
    };
    std::ranges::for_each(entering, add);
    for (const Wired& w : leaving) {
        const bool starts_shown = std::ranges::any_of(entering, [&](const Wired& e) { return e.action.does == Does::Hide && e.action.object == w.action.object; });
        if (!starts_shown) add(w);
    }
    f32 y = -kRowHeight;
    for (const ActorId id : hidden) {
        const model::Actor* object = model::find_actor(c.document(), id);
        if (object == nullptr) continue;
        Result<AuthoredGraph> made = with_switch(c, tools, next, *object, false, 1, y, true);
        if (!made.has_value()) return Status(why(made));
        next = std::move(made.value());
        y -= kRowHeight;
    }
    if (next == *before) return {};
    return store_graph(c, tools, name, std::make_shared<const AuthoredGraph>(std::move(next)), label);
}

// ---- One choice

Result<std::string> add_door(EditorController& c, const Tools& tools, ActorId zone, When when, const Action& action, f32 lift, const std::string& label) {
    const model::Actor& sender = *model::find_actor(c.document(), zone);
    const u64           opens = zone_event(sender, when), closes = zone_event(sender, when == When::Enter ? When::Leave : When::Enter);
    for (const HeldScript& held : scripts_in_map(c)) {
        std::optional<u32> open_at, close_at;
        for (const GraphNode& node : held.graph->nodes) {
            if (node.type != script::kOnEventType) continue;
            if (const NearStep step = near_step(*held.graph, node.id); step != NearStep::None) {
                const GraphNode* slides = slides_open(*held.graph);
                if (slides == nullptr || object_of(c.document(), *slides, "actor") != action.object) break;
                if (hears(node, opens) || hears(node, closes)) return refuse("This trigger zone already opens that door.");
                (step == NearStep::Comes ? open_at : close_at) = node.id;
                continue;
            }
            const std::vector<u32> run = run_from(*held.graph, node.id);
            const auto             moves = std::ranges::find_if(run, [&](u32 id) {
                const GraphNode& step = *held.graph->node(id);
                return step.type == "EnablePlatformNode" && is_on(step) && object_of(c.document(), step, "actor") == action.object;
            });
            if (moves == run.end()) continue;
            if (hears(node, opens) || hears(node, closes)) return refuse("This trigger zone already opens that door.");
            const script::Literal* row = value_of(*held.graph->node(*moves), "component");
            (row != nullptr && row->bits == static_cast<u64>(kMoverOpen) ? open_at : close_at) = node.id;
        }
        if (!open_at || !close_at) continue;
        // Another zone already made it a door: this one opens it too.
        AuthoredGraph next = *held.graph;
        for (const auto& [node, event] : {std::pair{*open_at, opens}, std::pair{*close_at, closes}}) {
            script::Edit more = script::add_event(next, *tools.catalog, node);
            if (!more.graph) return refuse(more.refusal);
            next = std::move(*more.graph);
            GraphNode& grown = *next.node(node);
            grown.literals[script::listener_literal("event", script::event_count(grown) - 1)] = literal(PinType::Symbol, event);
        }
        if (Status stored = store_graph(c, tools, held.name, std::make_shared<const AuthoredGraph>(std::move(next)), label); !stored.ok()) return why(stored);
        return held.name;
    }
    const ActorId ids[] = {*action.object};
    if (Status rows = c.make_mover(ids, Vec3{0.f, lift, 0.f}, kDoorSeconds, label); !rows.ok()) return why(rows);
    const model::Actor* door = model::find_actor(c.document(), *action.object);
    if (door == nullptr) return refuse("That object is gone.");
    if (when == When::Enter) {   // counted, so it stays open until the last player has left
        const Result<std::vector<script::StarterArg>> counted = near_door_args(c, opens, closes, 0.f, kDoorSeconds);
        if (!counted.has_value()) return why(counted);
        return ui::detail::add_driver_graph(c, *tools.library, *tools.catalog, kNearDoor, *door, counted.value(), label);
    }
    const script::StarterArg args[] = {
        {"open_on", literal(PinType::Symbol, opens)},
        {"close_on", literal(PinType::Symbol, closes)},
        {"collision_off_while_open", literal(PinType::Bool, 0)},   // the starter's "on": the body is switched off
    };
    return ui::detail::add_driver_graph(c, *tools.library, *tools.catalog, "mover", *door, args, label);
}

Result<std::string> add_own_script(EditorController& c, const Tools& tools, u64 event, const std::string& label) {
    script::Edit made = script::add_node(AuthoredGraph{}, *tools.catalog, script::kOnEventType, 0.f, 0.f);
    if (made.graph) made = script::set_literal(*made.graph, *tools.catalog, made.graph->nodes.back().id, "event", literal(PinType::Symbol, event));
    if (!made.graph) return refuse(made.refusal);
    const std::string name = free_name(*tools.store, "my_script");
    if (Status added = add_graph(c, tools, name, std::move(*made.graph), label); !added.ok()) return why(added);
    return name;
}

Result<AuthoredGraph> with_action(EditorController& c, const Tools& tools, const AuthoredGraph& into, const Action& action, u64 event, f32 y) {
    std::vector<script::StarterArg> args{{"event", literal(PinType::Symbol, event)}};
    switch (action.does) {
    case Does::Show:
    case Does::Hide: return with_switch(c, tools, into, *model::find_actor(c.document(), *action.object), action.does == Does::Show, event, y);
    case Does::PlaySound:
        args.push_back({"sound", literal(PinType::SoundSymbol, action.sound)});
        return with_pattern(c, tools, into, "sound_on_event", args, y);
    case Does::Message: {
        const std::optional<script::ScreenBinding> screen = script::screen_binding(c.document(), *action.object, action.component, action.element);
        if (!screen) return refuse("That screen is gone.");
        script::Literal text = literal(PinType::FixedText, 0);
        text.text = action.text;
        args.push_back({"text", text});
        args.push_back({"screen", {}, screen});
        return with_pattern(c, tools, into, "message_on_event", args, y);
    }
    case Does::Point: {
        const script::Team team = action.orange ? script::Team::Orange : script::Team::Blue;
        const auto*        pattern = tools.library->find_pattern("team_counter");
        const auto         param = [&](std::string_view name) { return std::ranges::find(pattern->params, name, &script::StarterParam::name); };
        if (pattern == nullptr || param("team") == pattern->params.end()) return refuse("Giving points is not in this version of the editor.");
        args.push_back({"team", literal(param("team")->type, action.orange ? 1 : 0)});
        args.push_back({"value_name", literal(PinType::Symbol, script::own_value_hash(kPointsValue, team))});
        return with_pattern(c, tools, into, "team_counter", args, y);
    }
    case Does::Teleport:
        args.push_back({"x", real(action.to.x)});
        args.push_back({"y", real(action.to.y)});
        args.push_back({"z", real(action.to.z)});
        return with_pattern(c, tools, into, "teleport_player_on_event", args, y);
    case Does::OpenDoor:
    case Does::OwnScript: break;
    }
    return refuse("A trigger zone can't do that.");
}

bool is_simple(Does does) { return does != Does::OpenDoor && does != Does::OwnScript; }

// The script that holds the zone's other choices.
std::optional<std::string> zone_script(const EditorController& c, ActorId zone) {
    for (const When when : {When::Enter, When::Leave}) {
        for (const Wired& w : wired_actions(c, zone, when)) {
            if (is_simple(w.action.does)) return w.graph;
        }
    }
    return std::nullopt;
}

Result<std::string> add_in_batch(EditorController& c, ActorId zone, When when, const Action& action, f32 lift, const std::string& label) {
    Result<Tools> found = tools_of(c);
    if (!found.has_value()) return why(found);
    const Tools& tools = found.value();
    const bool   needs_object = action.does == Does::Show || action.does == Does::Hide || action.does == Does::OpenDoor || action.does == Does::Message;
    if (needs_object && (!action.object || model::find_actor(c.document(), *action.object) == nullptr)) return refuse("Pick an object that is in the map.");
    if (Status can = needs_object && action.does != Does::Message ? object_refusal(c, *action.object, action.does) : Status{}; !can.ok()) return why(can);
    if (Status own = own_events(c, tools, zone, label); !own.ok()) return why(own);
    const u64 event = zone_event(*model::find_actor(c.document(), zone), when);
    if (action.does == Does::OpenDoor) return add_door(c, tools, zone, when, action, lift, label);
    if (action.does == Does::OwnScript) return add_own_script(c, tools, event, label);

    const bool switches = action.does == Does::Show || action.does == Does::Hide;
    if (switches && row_of(*model::find_actor(c.document(), *action.object), static_model()) != nullptr) {
        if (Status movable = c.make_movable(*action.object, label); !movable.ok()) return why(movable);
    }
    const std::optional<std::string> held = zone_script(c, zone);
    const AuthoredGraph              into = held ? *tools.store->get(*held) : AuthoredGraph{};
    f32                              y = 0.f;
    for (const GraphNode& node : into.nodes) y = std::max(y, node.y + kRowHeight);
    Result<AuthoredGraph> made = with_action(c, tools, into, action, event, y);
    if (!made.has_value()) return why(made);
    const std::string name = held ? *held : free_name(*tools.store, "zone");
    const Status      kept = held ? store_graph(c, tools, name, std::make_shared<const AuthoredGraph>(std::move(made.value())), label)
                                  : add_graph(c, tools, name, std::move(made.value()), label);
    if (!kept.ok()) return why(kept);
    if (Status hidden = hide_until_shown(c, tools, zone, name, label); !hidden.ok()) return why(hidden);
    return name;
}

Status drop_door_rows(EditorController& c, ActorId door, const std::string& label) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const auto&             store = c.session().graphs();
    if (!mover_drivers(c.document(), *store, c.session().export_map_name(), door).empty()) return {};
    for (const Symbol64 name : {kMoverOpen, kMoverClose}) {
        const model::Actor* actor = model::find_actor(c.document(), door);
        if (actor == nullptr) return {};
        const auto row = std::ranges::find_if(actor->components, [&](const auto& r) { return r.system == kPlatform && r.instance_name == name; });
        if (row == actor->components.end()) continue;
        if (Status removed = c.remove_component(door, static_cast<int>(row - actor->components.begin()), label); !removed.ok()) return removed;
    }
    return {};
}

Status remove_in_batch(EditorController& c, ActorId zone, When when, Wired wired, const std::string& label) {
    Result<Tools> found = tools_of(c);
    if (!found.has_value()) return Status(why(found));
    const Tools& tools = found.value();
    // The list may shift to the zone's own copy of the script, so the choice is found again by its place.
    const std::vector<Wired> before = wired_actions(c, zone, when);
    const auto               same = [&](const Wired& w) { return w.graph == wired.graph && w.node == wired.node; };
    const auto               place = std::ranges::find_if(before, same) - before.begin();
    if (place == std::ssize(before)) return Status(refuse("That choice is gone already."));
    if (Status own = own_events(c, tools, zone, label); !own.ok()) return own;
    std::vector<Wired> now = wired_actions(c, zone, when);
    if (place >= std::ssize(now)) return Status(refuse("That choice is gone already."));
    wired = std::move(now[static_cast<std::size_t>(place)]);

    const model::Actor&           sender = *model::find_actor(c.document(), zone);
    const u64                     enter = zone_event(sender, When::Enter), leave = zone_event(sender, When::Leave);
    const std::vector<HeldScript> scripts = scripts_in_map(c);
    const auto                    held = std::ranges::find(scripts, wired.graph, &HeldScript::name);
    if (held == scripts.end()) return Status(refuse("That choice is gone already."));
    const bool    door = wired.action.does == Does::OpenDoor;
    AuthoredGraph rest = *held->graph;
    for (const GraphNode& node : held->graph->nodes) {
        const bool leaves = door ? hears(node, enter) || hears(node, leave) : node.id == wired.node;
        if (!leaves) continue;
        const u64          other = when == When::Enter ? enter : leave;
        std::vector<std::size_t> heard;
        for (std::size_t k = 0; k < script::event_count(node); ++k) {
            const u64 event = node.literals.at(script::listener_literal("event", k)).bits;
            if (event == other || (door && (event == enter || event == leave))) heard.push_back(k);
        }
        if (heard.size() < script::event_count(node)) {   // another zone starts it too
            for (const std::size_t k : heard | std::views::reverse) {
                script::Edit less = script::remove_event(rest, *tools.catalog, node.id, k);
                if (!less.graph) return Status(refuse(less.refusal));
                rest = std::move(*less.graph);
            }
            continue;
        }
        script::Edit less = script::remove_nodes(rest, owned_by(rest, node.id));
        if (!less.graph) return Status(refuse(less.refusal));
        rest = std::move(*less.graph);
    }
    // The start steps that only hid what this choice showed don't keep the script alive.
    bool       gone = false;
    const bool hears_any = std::ranges::any_of(rest.nodes, [](const GraphNode& node) { return node.type == script::kOnEventType; });
    const bool counted = near_step(*held->graph, wired.node) != NearStep::None;
    if (!hears_any && (is_simple(wired.action.does) || counted)) rest = AuthoredGraph{};
    if (Status kept = keep_rest(c, tools, *held, std::move(rest), label, gone); !kept.ok()) return kept;
    if (door && gone && wired.action.object) return drop_door_rows(c, *wired.action.object, label);
    return gone || door ? Status{} : hide_until_shown(c, tools, zone, wired.graph, label);
}

const char* label_of(When when) { return when == When::Enter ? "When a player enters" : "When a player leaves"; }

}  // namespace

bool is_trigger_zone(const model::Actor& actor) { return row_of(actor, trigger_system()) != nullptr; }

std::vector<u64> zone_events(const model::Actor& actor) {
    std::vector<u64> out;
    for (const When when : {When::Enter, When::Leave})
        if (const u64 event = zone_event(actor, when); event != 0) out.push_back(event);
    return out;
}

Status give_fresh_events(EditorController& c, ActorId zone, const std::string& label) {
    std::map<When, u64> fresh;
    for (const When when : {When::Enter, When::Leave}) {
        const Result<u64> event = new_zone_event(c, when);
        if (!event.has_value()) return Status(why(event));
        fresh.emplace(when, event.value());
    }
    return set_zone_events(c, zone, fresh, label);
}

std::vector<Wired> wired_actions(const EditorController& c, ActorId zone, When when) {
    std::vector<Wired>  out;
    const model::Actor* actor = model::find_actor(c.document(), zone);
    const u64           event = actor != nullptr ? zone_event(*actor, when) : 0;
    if (event == 0) return out;
    for (const HeldScript& held : scripts_in_map(c)) {
        for (const GraphNode& node : held.graph->nodes) {
            if (!hears(node, event)) continue;
            if (std::optional<Action> action = read_action(c.document(), *held.graph, node.id)) out.push_back({std::move(*action), held.name, node.id});
        }
    }
    return out;
}

Status object_refusal(const EditorController& c, ActorId id, Does does) {
    const model::Actor* object = model::find_actor(c.document(), id);
    if (object == nullptr) return Status(refuse("That object is gone."));
    if (row_of(*object, static_model()) != nullptr) return does == Does::OpenDoor ? c.mover_refusal(id) : c.movable_refusal(id);
    if (row_of(*object, moving_model()) == nullptr) return Status(refuse("There is nothing to see on that object."));
    return does == Does::OpenDoor ? c.mover_refusal(id) : Status{};
}

Result<std::string> add_action(EditorController& c, ActorId zone, When when, const Action& action, f32 door_lift) {
    const std::string   label = label_of(when);
    BatchScope          step(c, label, false);
    Result<std::string> made = add_in_batch(c, zone, when, action, door_lift, label);
    if (made.has_value()) step.commit();
    return made;
}

Status remove_action(EditorController& c, ActorId zone, When when, const Wired& wired) {
    const std::string label = label_of(when);
    BatchScope        step(c, label, false);
    Status            done = remove_in_batch(c, zone, when, wired, label);
    if (done.ok()) step.commit();
    return done;
}

Result<std::string> change_action(EditorController& c, ActorId zone, When when, const Wired& wired, const Action& next, f32 door_lift) {
    const std::string label = label_of(when);
    BatchScope        step(c, label, false);
    if (Status removed = remove_in_batch(c, zone, when, wired, label); !removed.ok()) return why(removed);
    Result<std::string> made = add_in_batch(c, zone, when, next, door_lift, label);
    if (made.has_value()) step.commit();
    return made;
}

Status forget_zones(EditorController& c, std::span<const ActorId> going) {
    const auto stays = [&](u64 event) {
        return std::ranges::any_of(c.document().actors, [&](const model::Actor& a) {
            return std::ranges::find(going, a.id) == going.end() && (zone_event(a, When::Enter) == event || zone_event(a, When::Leave) == event);
        });
    };
    for (const ActorId zone : going) {
        for (const When when : {When::Enter, When::Leave}) {
            const model::Actor* actor = model::find_actor(c.document(), zone);
            if (actor == nullptr || !minted(c, zone_event(*actor, when)) || stays(zone_event(*actor, when))) continue;
            for (;;) {
                const std::vector<Wired> rows = wired_actions(c, zone, when);
                const auto               next = std::ranges::find_if(rows, [](const Wired& w) { return w.action.does != Does::OwnScript; });
                if (next == rows.end()) break;
                if (Status gone = remove_in_batch(c, zone, when, *next, "Delete"); !gone.ok()) return gone;
            }
        }
    }
    return {};
}

void tell_lost_objects(const EditorController& c, std::vector<PreflightFinding>& findings) {
    const auto lost_step = [](const PreflightFinding& f) { return f.code == "SCR.GRAPH.ACTOR_MISSING"; };
    if (std::ranges::none_of(findings, lost_step)) return;
    std::unordered_set<std::string> told;
    std::vector<PreflightFinding>   zones;
    for (const model::Actor& actor : c.document().actors) {
        if (!is_trigger_zone(actor)) continue;
        bool lost = false;
        for (const When when : {When::Enter, When::Leave}) {
            for (const Wired& w : wired_actions(c, actor.id, when)) {
                const bool needs_one = w.action.does == Does::Show || w.action.does == Does::Hide || w.action.does == Does::OpenDoor || w.action.does == Does::Message;
                if (!needs_one || w.action.object) continue;
                lost = true;
                told.insert(w.graph);
            }
        }
        if (!lost) continue;
        PreflightFinding& f = zones.emplace_back();
        f.code = "ZONE.OBJECT_GONE";
        f.message = "A trigger zone used an object that was deleted. Click here, then pick another object or remove that line in Details.";
        f.actors = {actor.id};
    }
    std::erase_if(findings, [&](const PreflightFinding& f) { return lost_step(f) && told.contains(f.graph); });
    std::ranges::move(zones, std::back_inserter(findings));
}

}  // namespace echo::ui::zones
