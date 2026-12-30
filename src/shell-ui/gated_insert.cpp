#include <ui/gated_insert.hpp>
#include <echo/foundation/id_name.hpp>

#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/mover_path.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

#include <echo/foundation/keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::gamemode {
namespace {
detail::InsertMutant g_mutant = detail::InsertMutant::None;
}

void detail::set_insert_mutant(InsertMutant m) noexcept { g_mutant = m; }

std::string request_family(const EditorController& c) { return std::string(c.play_preset().key); }

script::Edit gated_starter(const script::StarterLibrary& library, const script::NodeCatalog& catalog, std::string_view starter, std::string_view family,
                           std::span<const script::StarterArg> args) {
    if (evidence::TemplateGate gate = evidence::template_gate(false, starter); !gate.offered) return script::Edit{std::nullopt, std::move(gate.why)};
    script::Edit made = script::instantiate_starter(library, catalog, starter, family, args);
    if (made.graph && g_mutant != detail::InsertMutant::StarterUngated) gate_inserted_sends(made, catalog, family, {});
    if (made.graph && g_mutant_mover_static_collision) {
        for (script::GraphNode& n : made.graph->nodes) {
            if (n.type == "EnableCollisionNode") n.literals.at("enable").bits = 1;
        }
    }
    return made;
}

script::PatternInsert gated_pattern(const script::StarterLibrary& library, const script::NodeCatalog& catalog, const script::AuthoredGraph& into,
                                    std::string_view pattern, std::string_view family, std::span<const script::StarterArg> args,
                                    float x, float y) {
    if (evidence::TemplateGate gate = evidence::template_gate(true, pattern); !gate.offered) {
        return script::PatternInsert{script::Edit{std::nullopt, std::move(gate.why)}, {}};
    }
    script::PatternInsert ins = script::insert_pattern(library, catalog, into, pattern, family, args, x, y);
    if (!ins.edit.graph || g_mutant == detail::InsertMutant::PatternUngated) return ins;
    for (const u32 id : gate_inserted_sends(ins.edit, catalog, family, ins.nodes)) ins.nodes.push_back(id);
    return ins;
}

}  // namespace echo::ui::gamemode

namespace echo::ui {
namespace {

Status refuse_drive(std::string why) {
    return Status(std::vector{Diagnostic{Severity::Blocking, "UI.MOVER.DRIVE", std::move(why), {}, {}}});
}

script::Literal literal(script::PinType type, u64 bits) {
    script::Literal lit;
    lit.type = type;
    lit.bits = bits;
    return lit;
}

// mover_<name> when the object's name is a plain identifier, else mover_a<id>.
std::string mover_graph_base(const model::Actor& actor) {
    const bool plain = !actor.name.empty() && actor.name.size() <= 40 &&
                       std::ranges::all_of(actor.name, [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; });
    return "mover_" + (plain ? actor.name : "a" + std::to_string(static_cast<u32>(actor.id)));
}

std::vector<Diagnostic> diagnostics_of(const Status& s) { return {s.diagnostics().begin(), s.diagnostics().end()}; }

std::string free_graph_name(const script::GraphStore& store, const std::string& base, std::span<const std::string> taken) {
    std::string name = base;
    for (int n = 2; store.get(name) != nullptr || std::ranges::find(taken, name) != taken.end(); ++n) name = base + "_" + std::to_string(n);
    return name;
}

}  // namespace

namespace detail {
std::string free_mover_graph_name(const script::GraphStore& store, const model::Actor& actor, std::span<const std::string> taken) {
    return free_graph_name(store, mover_graph_base(actor), taken);
}
}  // namespace detail

Result<std::string> detail::add_driver_graph(EditorController& c, const script::StarterLibrary& library, const script::NodeCatalog& catalog,
                                             std::string_view starter, const model::Actor& object,
                                             std::span<const script::StarterArg> args, std::string_view label) {
    std::vector<script::StarterArg> bound;
    bound.reserve(args.size() + 1);
    bound.push_back({"object", literal(script::PinType::Actor, static_cast<u32>(object.id))});
    bound.insert(bound.end(), args.begin(), args.end());
    script::Edit made = gamemode::gated_starter(library, catalog, starter, gamemode::request_family(c), bound);
    if (!made.graph) return diagnostics_of(refuse_drive("The " + std::string(starter) + " starter refused: " + made.refusal));
    return store_driver_graph(c, object, std::move(*made.graph), label);
}

Result<std::string> detail::store_driver_graph(EditorController& c, const model::Actor& object, script::AuthoredGraph body, std::string_view label) {
    const std::optional<ActorId> host = script::level_script_owner(c.document());
    if (!host) return diagnostics_of(refuse_drive(script::attach_unavailable(c.document())));
    return store_level_graph(c, mover_graph_base(object), *host, std::move(body), label);
}

Result<std::string> detail::store_level_graph(EditorController& c, std::string_view base, ActorId fallback_host, script::AuthoredGraph body,
                                              std::string_view label) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (store == nullptr) return diagnostics_of(refuse_drive("The level has no script graphs to add this script to."));
    const ActorId     host = script::level_script_owner(c.document()).value_or(fallback_host);
    const std::string map  = c.session().export_map_name();
    std::string       name = free_graph_name(*store, std::string(base), {});
    if (!keys::map_scoped(map, name).has_value()) return diagnostics_of(refuse_drive("\"" + name + "\" cannot name a graph on this map."));
    const std::string text(label);
    persist::AuthoredCommand graph{
        std::make_unique<script::GraphEditCommand>(store, name, nullptr, std::make_shared<const script::AuthoredGraph>(std::move(body)), text),
        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
    if (Status s = c.submit_command(std::move(graph), text); !s.ok()) return diagnostics_of(s);
    if (g_fault_add_driver_graph_call > 0 && --g_fault_add_driver_graph_call == 0) {
        return diagnostics_of(refuse_drive("Forced failure (test fault) after storing " + name + "."));
    }
    auto attach = script::ScriptAttachCommand::make(c.document(), host, script::ScriptAttachCommand::Direction::Attach, map, name,
                                                    store->get(name)->instance);
    if (!attach.has_value()) return std::vector<Diagnostic>(attach.diagnostics().begin(), attach.diagnostics().end());
    persist::AuthoredCommand attached{std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}};
    if (Status s = c.submit_command(std::move(attached), text); !s.ok()) return diagnostics_of(s);
    return name;
}

Status make_driven_mover(EditorController& c, const script::EventRegistry& events, std::span<const ActorId> ids,
                         Vec3 offset, f32 duration, const MoverEvents& drive, std::string label, std::vector<std::string>* graphs,
                         Vec3 turn) {
    if (!drives_mover(drive) || g_mutant_mover_rows_only) return c.make_mover(ids, offset, duration, std::move(label), turn);
    std::string why;
    const script::StarterLibrary* library = gamemode::mode_starter_library(&why);
    const script::NodeCatalog*    catalog = script_catalog(&why);
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (library == nullptr || catalog == nullptr || store == nullptr) return refuse_drive("The mover graph cannot be built here: " + why);
    if (library->find("mover") == nullptr) return refuse_drive("This editor has no mover starter (data/templates/graphs/starters.tsv).");
    for (const u64 event : {drive.open_on, drive.close_on}) {
        if (event == 0 || events.find(event) != nullptr) continue;
        return refuse_drive(foundation::id_name(event, foundation::IdKind::Event) + " is no event the game or this level knows: pick one from the list.");
    }
    if (!std::isfinite(drive.auto_close) || drive.auto_close < 0.0f) return refuse_drive("Auto close is the seconds after the open, 0 or more.");
    const std::optional<ActorId> host = script::level_script_owner(c.document());
    if (!host) return refuse_drive(script::attach_unavailable(c.document()));
    const std::string map = c.session().export_map_name();
    u32 wait{};
    std::memcpy(&wait, &drive.auto_close, sizeof wait);

    BatchScope batch(c, label, false);
    if (Status rows = c.make_mover(ids, offset, duration, label, turn); !rows.ok()) return rows;
    std::vector<std::string> added;
    for (const ActorId id : ids) {
        const model::Actor* actor = model::find_actor(c.document(), id);
        if (actor == nullptr) return refuse_drive("An object of the mover is gone.");
        std::vector<script::StarterArg> args{{"auto_close", literal(script::PinType::Real, wait)},
                                             {"collision_off_while_open", literal(script::PinType::Bool, drive.collision_off_while_open ? 0u : 1u)}};
        u64 open_on = drive.open_on, close_on = drive.close_on;
        if (g_mutant_mover_listens_relay) {
            const std::string name = detail::free_mover_graph_name(*store, *actor, {});
            open_on  = static_cast<u64>(keys::map_scoped(map, name + "_open").value().hash);
            close_on = static_cast<u64>(keys::map_scoped(map, name + "_close").value().hash);
        }
        if (open_on != 0) args.push_back({"open_on", literal(script::PinType::Symbol, open_on)});
        if (close_on != 0) args.push_back({"close_on", literal(script::PinType::Symbol, close_on)});
        Result<std::string> made = detail::add_driver_graph(c, *library, *catalog, "mover", *actor, args, label);
        if (!made.ok()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        added.push_back(std::move(made.value()));
    }
    batch.commit();
    if (graphs != nullptr) *graphs = std::move(added);
    return {};
}

// Any moving-platform row makes it a mover: a stock catapult's launch and return rows move it as surely as a door's.
bool is_mover(const model::Actor& a) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    if (g_path_mutant != PathMutant::DoorRowsOnly) return model::has_platform_rows(a);
    return model::find_component(a, kPlatform, kMoverOpen) != nullptr || model::find_component(a, kPlatform, kMoverClose) != nullptr ||
           is_path_mover(a);
}

std::optional<MoverShape> mover_shape(const model::Actor& a) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const model::ComponentInstance* open = model::find_component(a, kPlatform, kMoverOpen);
    if (open == nullptr) return std::nullopt;
    const auto value = [&](std::string_view name) -> const model::FieldValue* {
        const std::optional<FieldId> id = model::physics::field_id("CPlatformCRWin10", name);
        if (!id) return nullptr;
        const auto at = std::ranges::find(open->fields, *id, &std::pair<FieldId, model::FieldValue>::first);
        return at != open->fields.end() ? &at->second : nullptr;
    };
    const auto real = [&](std::string_view name) {
        const model::FieldValue* v = value(name);
        const f32* f = v != nullptr ? std::get_if<f32>(&v->v) : nullptr;
        return f != nullptr && std::isfinite(*f) ? *f : 0.0f;
    };
    const model::FieldValue* begin = value("update.beginpoint");
    const model::FieldValue* end   = value("update.endpoint");
    const Vec3* from = begin != nullptr ? std::get_if<Vec3>(&begin->v) : nullptr;
    const Vec3* to   = end != nullptr ? std::get_if<Vec3>(&end->v) : nullptr;
    if (from == nullptr || to == nullptr) return std::nullopt;
    MoverShape shape{*from, *to, Vec3{to->x - from->x, to->y - from->y, to->z - from->z}, {}, 0.0f};
    const f32 length = std::sqrt(shape.offset.x * shape.offset.x + shape.offset.y * shape.offset.y + shape.offset.z * shape.offset.z);
    const f32 speed  = real("init.speed");
    if (!(length > 0.0f) || !(speed > 0.0f) || !std::isfinite(length / speed)) return std::nullopt;
    shape.duration = length / speed;
    const Vec3 spin{real("update.rotationx"), real("update.rotationy"), real("update.rotationz")};
    shape.turn = Vec3{spin.x * shape.duration, spin.y * shape.duration, spin.z * shape.duration};
    const bool turns = shape.turn.x != 0.0f || shape.turn.y != 0.0f || shape.turn.z != 0.0f;
    const Vec3 hop{shape.offset.x - kMoverTurnPath.x, shape.offset.y - kMoverTurnPath.y, shape.offset.z - kMoverTurnPath.z};
    if (turns && std::sqrt(hop.x * hop.x + hop.y * hop.y + hop.z * hop.z) < 1e-5f) shape.offset = Vec3{};
    return shape;
}

namespace {

enum class PlatformRole : u8 { Other, Opens, Closes };

// nullopt: the node runs no platform of `actor`.
bool names_actor(const model::Document& doc, const script::GraphNode& node, ActorId actor) {
    return std::ranges::any_of(node.literals, [&](const auto& port) {
        const script::Literal& lit = port.second;
        if (lit.type != script::PinType::Actor || lit.game_none || lit.external) return false;
        const model::Actor* target = script::referenced_actor(doc, lit);
        return target != nullptr && target->id == actor;
    });
}

std::optional<PlatformRole> platform_role(const model::Document& doc, const script::GraphNode& node, ActorId actor) {
    if (node.type != "EnablePlatformNode" || !names_actor(doc, node, actor)) return std::nullopt;
    const auto component = node.literals.find("component");
    const auto enable    = node.literals.find("enable");
    if (component == node.literals.end() || enable == node.literals.end() || enable->second.bits == 0) return PlatformRole::Other;
    if (component->second.bits == static_cast<u64>(kMoverOpen)) return PlatformRole::Opens;
    if (component->second.bits == static_cast<u64>(kMoverClose)) return PlatformRole::Closes;
    return PlatformRole::Other;
}

}  // namespace

bool mover_event_matches(std::string_view label, std::string_view filter) {
    if (filter.empty()) return true;
    if (g_mutant_mover_filter_cased) return label.find(filter) != std::string_view::npos;
    return !std::ranges::search(label, filter, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            }).empty();
}

std::vector<MoverDriver> mover_drivers(const model::Document& doc, const script::GraphStore& graphs, std::string_view map, ActorId actor) {
    std::vector<MoverDriver> out;
    if (g_mutant_mover_drivers_none) return out;
    std::map<std::string, u64> attached;
    for (script::Attached& a : script::attached_scripts(doc, graphs, map)) {
        if (a.graph) attached.emplace(std::move(*a.graph), a.asset);
    }
    for (const auto& [name, asset] : attached) {
        std::shared_ptr<const script::AuthoredGraph> body = graphs.get(name);
        if (!body) continue;
        std::unordered_map<u32, PlatformRole> roles;
        std::unordered_map<u32, bool> collision_enables;   // the object's EnableCollisionNodes, by their enable literal
        std::unordered_map<u32, const script::GraphNode*> by_id;
        for (const script::GraphNode& node : body->nodes) {
            by_id.emplace(node.id, &node);
            if (const std::optional<PlatformRole> role = platform_role(doc, node, actor)) roles.emplace(node.id, *role);
            if (node.type == "EnableCollisionNode" && names_actor(doc, node, actor)) {
                const auto enable = node.literals.find("enable");
                if (enable != node.literals.end()) collision_enables.emplace(node.id, enable->second.bits != 0);
            }
        }
        if (roles.empty()) continue;
        std::unordered_map<u32, std::vector<u32>> preds, succs;
        for (const script::ExecLink& link : body->links) {
            preds[link.to].push_back(link.from);
            succs[link.from].push_back(link.to);
        }
        MoverDriver& driver = out.emplace_back();
        driver.graph = name;
        driver.asset = asset;
        for (const PlatformRole wanted : {PlatformRole::Opens, PlatformRole::Closes}) {
            const PlatformRole other = wanted == PlatformRole::Opens ? PlatformRole::Closes : PlatformRole::Opens;
            std::vector<u32>        stack;
            std::unordered_set<u32> seen;
            for (const auto& [id, role] : roles) {
                if (role == wanted && seen.insert(id).second) stack.push_back(id);
            }
            std::vector<MoverTrigger> found;
            while (!stack.empty()) {
                const u32 id = stack.back();
                stack.pop_back();
                if (script::waits_for_kept_state(*body, id)) continue;   // it follows the state the triggers set
                const auto from = preds.find(id);
                if (from == preds.end()) {
                    const auto node = by_id.find(id);
                    if (node == by_id.end() || roles.contains(id)) continue;   // an unwired EnablePlatform runs nothing
                    const script::GraphNode& start = *node->second;
                    const bool opens = wanted == PlatformRole::Opens;
                    if (start.type != "OnEvent" || !start.literals.contains("event")) {
                        found.push_back({id, 0, opens, start.type});
                        continue;
                    }
                    const std::size_t events = g_mutant_mover_first_event_only ? 1 : script::event_count(start);
                    for (std::size_t k = 0; k < events; ++k) {
                        found.push_back({id, start.literals.at(script::listener_literal("event", k)).bits, opens, start.type, k});
                    }
                    continue;
                }
                for (const u32 p : from->second) {
                    const auto role = roles.find(p);
                    if (role != roles.end() && role->second == other) continue;
                    if (seen.insert(p).second) stack.push_back(p);
                }
            }
            std::ranges::stable_sort(found, {}, &MoverTrigger::node);
            driver.triggers.insert(driver.triggers.end(), found.begin(), found.end());
        }
        if (!collision_enables.empty() && !g_mutant_mover_collision_unread) {
            // The off may sit before the open platform (mover form) or beside it (door form), so walk forward from the
            // triggers. The open walk stops at a close platform: an auto close's restore is no "off while open".
            const auto turns = [&](bool from_opens, bool enable) {
                std::vector<u32>        stack;
                std::unordered_set<u32> seen;
                for (const MoverTrigger& t : driver.triggers) {
                    if ((t.opens || !from_opens) && seen.insert(t.node).second) stack.push_back(t.node);
                }
                while (!stack.empty()) {
                    const u32 id = stack.back();
                    stack.pop_back();
                    const auto toggle = collision_enables.find(id);
                    if (toggle != collision_enables.end() && toggle->second == enable) return true;
                    const auto role = roles.find(id);
                    if (from_opens && role != roles.end() && role->second == PlatformRole::Closes) continue;
                    const auto next = succs.find(id);
                    if (next == succs.end()) continue;
                    for (const u32 n : next->second) {
                        if (seen.insert(n).second) stack.push_back(n);
                    }
                }
                return false;
            };
            driver.collision_off_while_open = turns(true, false) && turns(false, true);
        }
        driver.body = std::move(body);
    }
    return out;
}

Status retarget_mover_trigger(EditorController& c, const script::EventRegistry& events, std::string_view graph, u32 node, u64 event,
                              std::string label, std::size_t listener_index) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const std::shared_ptr<const script::AuthoredGraph> before = store != nullptr ? store->get(graph) : nullptr;
    if (before == nullptr) return refuse_drive("Script graph '" + std::string(graph) + "' is gone.");
    if (event == 0 || events.find(event) == nullptr) return refuse_drive("Pick an event the game or this level knows.");
    auto after = std::make_shared<script::AuthoredGraph>(*before);
    const auto listener = std::ranges::find(after->nodes, node, &script::GraphNode::id);
    if (listener == after->nodes.end() || listener->type != "OnEvent") {
        return refuse_drive("Node " + std::to_string(node) + " of '" + std::string(graph) + "' is no OnEvent listener.");
    }
    if (listener_index >= script::event_count(*listener)) {
        return refuse_drive("OnEvent node " + std::to_string(node) + " of '" + std::string(graph) + "' has no event "
                            + std::to_string(listener_index + 1) + ".");
    }
    script::Literal& held = listener->literals[script::listener_literal("event", listener_index)];
    if (held.type == script::PinType::Symbol && held.bits == event) return {};
    held = literal(script::PinType::Symbol, event);
    persist::AuthoredCommand edit{
        std::make_unique<script::GraphEditCommand>(store, std::string(graph), before, std::shared_ptr<const script::AuthoredGraph>(std::move(after)), label),
        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
    return c.submit_command(std::move(edit), label);
}

}  // namespace echo::ui
