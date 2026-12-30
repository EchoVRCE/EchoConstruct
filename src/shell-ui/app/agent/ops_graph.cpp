// MCP_DESIGN 10.2-10.3: the graph.* ec_edit ops and the `graphs` compiler (op form). Each op folds one of the
// graph panel's pure functions over the graph's current snapshot and, only when that function accepts, submits
// one GraphEditCommand through the controller, as the panel's commit() does; the batch's BatchScope makes the
// whole call one History step. Only graphs the panel can edit are edited: authored graphs, and a stock script
// once graph.open_stock opened its recompile-verified lift.

#include <algorithm>
#include <bit>
#include <cctype>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstring>
#include <map>

#include <echo/document-model/mode_spec.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/graph_refactor.hpp>
#include <echo/scripting/port_roles.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/goal_flash_make.hpp>
#include <ui/event_xref.hpp>
#include <ui/gated_insert.hpp>
#include <ui/graph_check.hpp>
#include <ui/names.hpp>
#include <ui/light_label.hpp>
#include <ui/object_links.hpp>
#include <ui/object_names.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/script_instances.hpp>
#include <ui/session.hpp>

#include "content.hpp"
#include "graph_files.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"
#include "script_graphs.hpp"
#include "texture_files.hpp"
#include "entity_registry.hpp"   // the comment kind

namespace echo::agent {

namespace {

using script::AuthoredGraph;
using script::Edit;
using GraphPtr = std::shared_ptr<const AuthoredGraph>;

template <class T>
Result<T> fail(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

template <class T, class U>
Result<T> fail_from(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

Result<OpResult> fail_status(const Status& s) {
    return Result<OpResult>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
}

std::string node_handle(std::string_view graph, u32 id) { return "n:" + std::string(graph) + "/" + std::to_string(id); }
std::string graph_handle(std::string_view graph) { return "g:" + std::string(graph); }

struct Target {
    std::shared_ptr<script::GraphStore> store;
    std::string                         name;
    GraphPtr                            graph;
};

std::optional<ScriptVerdict> verdict_of(const ui::EditorController& c, u64 asset) {
    for (ScriptVerdict& v : script_verdicts(c)) {
        if (v.asset == asset) return std::move(v);
    }
    return std::nullopt;
}

Result<Target> editable_graph(const OpContext& ctx, const Json& args) {
    const std::string& name = args["graph"].as_string();
    if (name.empty()) return fail<Target>("E_ARGS", "graph.* ops need \"graph\"");
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!store) return fail<Target>("E_UNAVAILABLE", "No level is open");
    if (GraphPtr g = store->get(name)) return Target{store, name, std::move(g)};
    if (const std::optional<u64> asset = script_asset_of(name)) {
        const std::optional<ScriptVerdict> v = verdict_of(ctx.shell, *asset);
        if (!v) return fail<Target>("E_GRAPH_UNKNOWN", "This level runs no stock script " + foundation::id_name(*asset, IdKind::Script));
        if (v->editable) {
            return fail<Target>("E_SCRIPT_NOT_OPENED", "Script " + foundation::id_name(*asset, IdKind::Script) +
                                                           " is verified (equivalent) but not open as a graph; open it first with "
                                                           "graph.open_stock {asset, graph}");
        }
        return fail<Target>("E_SCRIPT_NOT_EDITABLE", "Script " + foundation::id_name(*asset, IdKind::Script) + " is not editable (" + v->verdict + "): " + v->why);
    }
    return fail<Target>("E_GRAPH_UNKNOWN", "No graph \"" + name + "\"; make one with graph.create");
}

const script::NodeCatalog* catalog_or_null() { return script_node_catalog(); }

Result<OpResult> submit_graph(OpContext& ctx, const std::shared_ptr<script::GraphStore>& store, const std::string& name, GraphPtr before,
                              GraphPtr after, std::string label, OpResult res) {
    if (g_mutant_graph_store_direct) {
        store->set(name, std::move(after));
    } else {
        persist::AuthoredCommand authored{std::make_unique<script::GraphEditCommand>(store, name, std::move(before), std::move(after), label),
                                          persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
        if (Status s = ctx.shell.submit_command(std::move(authored), std::move(label)); !s.ok()) return fail_status(s);
    }
    if (res.added.empty()) res.changed.push_back(graph_handle(name));
    return res;
}

// A set to the value already there is a no-op, reported in the op's warnings rather than refused.
std::string unchanged_note(std::string_view what) { return "unchanged: " + std::string(what); }

Result<OpResult> commit(OpContext& ctx, const Target& t, Edit edit, std::string label, OpResult res = {}) {
    if (!edit.graph && edit.unchanged) {
        res.warnings.push_back(unchanged_note(edit.refusal));
        return res;
    }
    if (!edit.graph) return failed("E_GRAPH_REFUSED", edit.refusal);
    return submit_graph(ctx, t.store, t.name, t.graph, std::make_shared<const AuthoredGraph>(std::move(*edit.graph)), std::move(label),
                        std::move(res));
}

Result<u32> resolve_node(const OpContext& ctx, const Target& t, const Json& v) {
    if (v.is_number()) {
        const double id = v.as_number();
        if (id < 0 || id != std::floor(id) || id > 4294967295.0 || t.graph->node(static_cast<u32>(id)) == nullptr) {
            return fail<u32>("E_NODE_UNKNOWN", "Graph \"" + t.name + "\" has no node " + v.dump());
        }
        return static_cast<u32>(id);
    }
    std::string s = v.as_string();
    if (s.starts_with("$")) {
        std::string_view ref = std::string_view(s).substr(1);
        std::size_t      k   = 1;   // $as.<k>: the k-th node that op added (a pattern's node k)
        if (const std::size_t dot = ref.rfind('.'); dot != std::string_view::npos) {
            const std::string_view digits = ref.substr(dot + 1);
            if (std::from_chars(digits.data(), digits.data() + digits.size(), k).ptr == digits.data() + digits.size() && !digits.empty()) {
                ref = ref.substr(0, dot);
            } else {
                k = 1;
            }
        }
        const auto it = ctx.handles.bound.find(ref);
        if (it == ctx.handles.bound.end() || it->second.added.empty()) return fail<u32>("E_REF_UNBOUND", s + " names no node an earlier op added");
        if (k == 0 || k > it->second.added.size()) {
            return fail<u32>("E_REF_UNBOUND", s + ": that op added " + std::to_string(it->second.added.size()) + " node(s), numbered from 1");
        }
        const KeyText& added = it->second.added[k - 1];
        if (const auto text = added.text_form()) s = std::string(*text);
        else return fail<u32>("E_NODE_UNKNOWN", s + " names an object that op added, not a node");
    }
    if (s.starts_with("n:")) {
        const std::size_t slash = s.rfind('/');
        if (slash == std::string::npos || s.substr(2, slash - 2) != t.name) {
            return fail<u32>("E_ARGS", "Node " + s + " is not in graph \"" + t.name + "\"");
        }
        s = s.substr(slash + 1);
    }
    const std::optional<u64> id = script_asset_of(s);
    if (!id || t.graph->node(static_cast<u32>(*id)) == nullptr) return fail<u32>("E_NODE_UNKNOWN", "Graph \"" + t.name + "\" has no node " + v.dump());
    return static_cast<u32>(*id);
}

// Exits by ordinal, or by the names the panel shows for the shared exit hashes.
Result<u32> exit_ref(const script::NodeCatalog& cat, const GraphPtr& g, u32 node, const Json& v) {
    if (!v.is_string()) return static_cast<u32>(v.as_number(0));
    const std::string& name = v.as_string();
    const u64 hash = name == "true" || name == "body" ? script::kBranchTrueHash
                     : name == "false"                ? script::kBranchFalseHash
                     : name == "done"                 ? script::kForLoopDoneHash
                     : name == "default"              ? script::kDefaultExitHash
                                                      : 0;
    const script::GraphNode*    n = g->node(node);
    const script::NodeTypeInfo* e = n ? cat.find(n->type) : nullptr;
    if (hash != 0 && e != nullptr) {
        for (const script::CatalogExit& x : script::node_exits(*n, *e)) {
            if (x.name_hash == hash) return x.ordinal;
        }
    }
    return fail<u32>("E_ARGS", "Node " + std::to_string(node) + " has no exit \"" + name + "\"; give the ordinal (node_type lists them)");
}

// A symbol input's value by the name the graph panel's Pick list shows: an event by its name in level_events (fresh
// after an event.mint, which publishes nothing), a sound or another symbol by its level_symbols label. Another
// symbol that no graph uses yet takes the name itself, as the list's Use name does.
std::optional<script::Literal> symbol_named(const ui::EditorController& c, ui::SymbolKind kind, script::PinType type, std::string_view name) {
    const auto same = [](std::string_view a, std::string_view b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                   return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
               });
    };
    if (kind == ui::SymbolKind::Event) {
        const script::EventRef* found = nullptr;
        for (const script::EventRef& e : level_events(c).all()) {
            if (!same(e.name, name)) continue;
            if (found != nullptr) return std::nullopt;
            found = &e;
        }
        // A bare name is this map's "<map>/<name>", the name event.mint and a trigger's Enter event take.
        if (found == nullptr && name.find('/') == std::string_view::npos && !g_mutant_bare_event_unscoped) {
            const Result<keys::MapScopedKey> key = keys::map_scoped(c.session().export_map_name(), name);
            if (key.has_value()) {
                const script::EventRef* scoped = level_events(c).find(static_cast<u64>(key.value().hash));
                if (scoped != nullptr && same(scoped->name, key.value().name)) found = scoped;
            }
        }
        if (found == nullptr) return std::nullopt;
        return script::Literal{type, found->hash, {}};
    }
    if (const ui::SymbolChoice* choice = level_symbols(c).by_label(kind, name)) return ui::picked_symbol(type, *choice);
    if (kind == ui::SymbolKind::Other) return ui::named_symbol(type, name);
    return std::nullopt;
}

// The one object a script input names, by anything resolve_targets takes; a refusal says which input asked.
Result<const model::Actor*> object_for(const OpContext& ctx, const std::string& input, const Json& value) {
    const auto refused = [&](std::span<const Diagnostic> why) {
        std::vector<Diagnostic> out(why.begin(), why.end());
        for (Diagnostic& d : out) d.message = "'" + input + "': " + d.message;
        return Result<const model::Actor*>(std::move(out));
    };
    const Result<std::vector<std::string>> handles = resolve_targets(ctx, value, 1);
    if (!handles.ok()) return refused(handles.diagnostics());
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return refused(actors.diagnostics());
    if (actors.value().size() != 1) return fail<const model::Actor*>("E_ARGS", "'" + input + "' takes one object");
    return model::find_actor(ctx.shell.document(), actors.value().front());
}

Result<script::Literal> literal_from(const OpContext& ctx, const script::NodeCatalog& cat, const AuthoredGraph& g, u32 node,
                                     const std::string& port, const Json& value) {
    using script::PinType;
    const std::vector<script::CatalogPort> ports = script::node_ports(g, cat, node);
    const script::CatalogPort*             p     = nullptr;
    std::string                            inputs;
    for (const script::CatalogPort& q : ports) {
        if (q.output) continue;
        inputs += (inputs.empty() ? "" : ", ") + q.name;
        if (q.name == port) p = &q;
    }
    if (p == nullptr) return fail<script::Literal>("E_PORT_UNKNOWN", "Node " + std::to_string(node) + " has no input '" + port + "'; its inputs: " + inputs);
    script::Literal lit;
    lit.type = p->type;
    const std::string want = std::string(script::pin_type_name(p->type));
    const auto mismatch = [&] { return fail<script::Literal>("E_LITERAL_TYPE", "'" + port + "' takes " + want + ", not " + value.dump()); };
    // GOALFLASH-V3 §4.6: a light port takes the light's handle or exact name and stores its engine id.
    const script::GraphNode* role_node = g.node(node);
    const auto role = role_node != nullptr ? script::port_role(role_node->type, port) : std::nullopt;
    if (role && value.is_string() && !value.as_string().starts_with("0x")) {
        if (*role == script::PortRole::ThisLevel) {
            if (value.as_string() != ui::kThisLevelLabel) return fail<script::Literal>("E_LITERAL_TYPE", "'" + port + "' takes \"this level\", not " + value.dump());
            return script::this_level_literal();
        }
        Result<script::Literal> light = ui::light_literal_from_text(ctx.shell.document(), value.as_string());
        if (!light.ok()) return fail_from<script::Literal>(light);
        return light.value();
    }
    switch (p->type) {
    case PinType::Int:
        if (!value.is_number() || value.as_number() != std::floor(value.as_number())) return mismatch();
        lit.bits = static_cast<u64>(static_cast<i64>(value.as_number()));
        break;
    case PinType::Real: {
        if (!value.is_number()) return mismatch();
        const float f = static_cast<float>(value.as_number());
        u32 bits{};
        std::memcpy(&bits, &f, sizeof bits);
        lit.bits = bits;
        break;
    }
    case PinType::Bool:
        if (!value.is_bool()) return mismatch();
        lit.bits = value.as_bool() ? 1 : 0;
        break;
    case PinType::Text:
    case PinType::FixedText:
        if (!value.is_string()) return mismatch();
        lit.text       = value.as_string();
        lit.empty_text = lit.text.empty();
        break;
    case PinType::Symbol:
    case PinType::SoundSymbol: {
        if (!value.is_string()) return mismatch();
        const std::string&       text = value.as_string();
        const script::GraphNode* at   = g.node(node);
        const ui::SymbolKind     kind = ui::symbol_kind_of(at != nullptr ? std::string_view(at->type) : std::string_view(), port, p->type);
        if (text == "none") {
            lit = ui::cleared_symbol(p->type);
            break;
        }
        if (ui::symbol_names_object(port, p->type)) {
            // Sending back what the input holds is no new name: a game script may hold an object of another level.
            const std::optional<u64> held = text.starts_with("0x") ? script_asset_of(text) : std::nullopt;
            if (held && at != nullptr) {
                const auto now = at->literals.find(port);
                if (now != at->literals.end() && now->second.bits == *held) return now->second;
            }
            if (held == ui::kNoSymbol || held == u64{0}) {   // both read "None" in the editor
                lit = ui::cleared_symbol(p->type);
                break;
            }
            if (held.value_or(static_cast<u64>(rad_hash(text))) == ui::kLocalPlayer) {
                lit = ui::named_symbol(p->type, "Player");
                break;
            }
            const Result<const model::Actor*> object = object_for(ctx, port, value);
            if (!object.ok()) return fail_from<script::Literal>(object);
            lit.bits = static_cast<u64>(object.value()->nodeid);
            lit.text = ui::shown_object_name(*object.value());
            break;
        }
        if (text.starts_with("$")) {
            return fail<script::Literal>("E_LITERAL_TYPE", "'" + port + "' takes the name of " + (kind == ui::SymbolKind::Event ? "an " : "a ") +
                                                               std::string(ui::symbol_kind_noun(kind)) + ", and " + text +
                                                               " names what an earlier op made; give the name itself, or $name.value.<key> for a value that op returned");
        }
        if (text.starts_with("0x")) {
            const std::optional<u64> hash = script_asset_of(text);
            if (!hash) return fail<script::Literal>("E_LITERAL_TYPE", "'" + port + "' takes a name, \"none\" or \"0x<hash>\", not " + value.dump());
            lit.bits = *hash;
            break;
        }
        std::optional<script::Literal> named = symbol_named(ctx.shell, kind, p->type, text);
        if (!named) {
            const std::string noun(ui::symbol_kind_noun(kind));
            return fail<script::Literal>(kind == ui::SymbolKind::Event ? "E_EVENT_UNKNOWN" : "E_LITERAL_TYPE",
                                         "'" + port + "': no " + noun + " is named \"" + text + "\"; list them with ec_read "
                                         "{\"k\":\"script\",\"op\":\"symbols\",\"kind\":\"" + noun + "\",\"query\":\"...\"}");
        }
        lit = std::move(*named);
        break;
    }
    case PinType::Actor: {
        if (value.as_string() == "none") {
            lit.bits      = script::kMissingActor;
            lit.game_none = true;
            break;
        }
        const Result<const model::Actor*> object = object_for(ctx, port, value);
        if (!object.ok()) return fail_from<script::Literal>(object);
        lit.bits = static_cast<u32>(object.value()->id);
        break;
    }
    default: return fail<script::Literal>("E_LITERAL_TYPE", "'" + port + "' (" + want + ") cannot be set as a literal; wire a value into it");
    }
    return lit;
}

// The ports that name an event: a guessed hash there commits silently and never fires in game.
bool is_event_port(std::string_view type, std::string_view port) { return ui::names_an_event(type, port); }

// `notes` collects the ports that already held their value; those sets change nothing.
Result<AuthoredGraph> apply_literals(const OpContext& ctx, const script::NodeCatalog& cat, AuthoredGraph g, u32 node, const Json& lits,
                                     std::vector<std::string>& notes) {
    for (std::size_t i = 0; i < lits.keys().size(); ++i) {
        const std::string& port = lits.keys()[i];
        Result<script::Literal> lit = literal_from(ctx, cat, g, node, port, lits.items()[i]);
        if (!lit.ok()) return fail_from<AuthoredGraph>(lit);
        const script::GraphNode* n = g.node(node);
        const bool cleared = lit.value().bits == ui::kNoSymbol;
        if (n != nullptr && !cleared && is_event_port(n->type, port) && !g_mutant_events_unchecked && level_events(ctx.shell).find(lit.value().bits) == nullptr) {
            return fail<AuthoredGraph>("E_EVENT_UNKNOWN", "'" + port + "': " + foundation::id_name(lit.value().bits, IdKind::Event) +
                                                              " is no event the game or this level knows; look one up with "
                                                              "ec_read {\"k\":\"script\",\"op\":\"events\",\"query\":\"...\"}");
        }
        Edit e = script::set_literal(g, cat, node, port, lit.value());
        if (!e.graph && e.unchanged) {
            notes.push_back(unchanged_note("'" + port + "' already holds that value"));
            continue;
        }
        if (!e.graph) return fail<AuthoredGraph>("E_GRAPH_REFUSED", e.refusal);
        g = std::move(*e.graph);
    }
    return g;
}

// The prologue every node op shares: the target graph and the catalogue, or the refusal.
#define GRAPH_OP_PROLOGUE                                                                          \
    Result<Target> target = editable_graph(ctx, args);                                             \
    if (!target.ok()) return fail_from<OpResult>(target);                                          \
    const Target&              t   = target.value();                                               \
    const script::NodeCatalog* cat = catalog_or_null();                                            \
    if (cat == nullptr) return failed("E_UNAVAILABLE", "The script node catalogue files were not found")

#define NODE_ARG(var, key)                                  \
    Result<u32> var##_ref = resolve_node(ctx, t, args[key]); \
    if (!var##_ref.ok()) return fail_from<OpResult>(var##_ref); \
    const u32 var = var##_ref.value()

Result<OpResult> run_add_node(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    const std::string& type = args["type"].as_string();
    const script::NodeTypeInfo* e = cat->find(type);
    if (e == nullptr || !script::placeable(*e)) {
        return failed("E_NOT_IN_CATALOG", "No palette node \"" + type + "\"; search with {k:\"script\",op:\"catalog\",query}");
    }
    float x = 0, y = 0;
    if (const Json& at = args["at"]; at.is_array() && at.size() >= 2) {
        x = static_cast<float>(at[std::size_t{0}].as_number());
        y = static_cast<float>(at[std::size_t{1}].as_number());
    } else if (!t.graph->nodes.empty()) {
        for (const script::GraphNode& n : t.graph->nodes) x = std::max(x, n.x + 240.0f);
    }
    const u32 id = t.graph->next_id();
    Edit added = script::add_node(*t.graph, *cat, type, x, y);
    if (!added.graph) return failed("E_GRAPH_REFUSED", added.refusal);
    if (added.graph->node(id) == nullptr) return failed("E_INTERNAL", "add_node did not place the node at id " + std::to_string(id));
    OpResult              res;
    Result<AuthoredGraph> lit = apply_literals(ctx, *cat, std::move(*added.graph), id, args["lit"], res.warnings);
    if (!lit.ok()) return fail_from<OpResult>(lit);
    res.added.push_back(node_handle(t.name, id));
    res.value_json = R"({"node":)" + std::to_string(id) + "}";
    Edit placed = script::with_receiver(Edit{std::move(lit.value()), {}}, *cat, id);
    if (placed.graph && placed.graph->nodes.back().id != id) res.added.push_back(node_handle(t.name, placed.graph->nodes.back().id));
    return commit(ctx, t, std::move(placed), "Add " + e->friendly, std::move(res));
}

// A pattern parameter: a number for int and real, "blue" or "orange" for team, "0x<hash>" for an event, a string for
// text, "actor:<nodeid>[|<component>|<element>]" for a screen, an object handle or an array of them for actors.
Result<script::StarterArg> pattern_arg(const OpContext& ctx, const script::StarterParam& param, const Json& value) {
    using script::PinType;
    script::Literal lit;
    lit.type = param.team || param.player ? PinType::Int : param.type;
    const auto mismatch = [&](const char* want) {
        return fail<script::StarterArg>("E_LITERAL_TYPE", "'" + param.name + "' takes " + want + ", not " + value.dump());
    };
    if (param.screen) {
        Result<script::ScreenBinding> screen = ui::gamemode::resolve_screen_arg(ctx.shell.document(), value.as_string());
        if (!screen.has_value()) return fail<script::StarterArg>("E_ARGS", "'" + param.name + "': " + screen.diagnostics().front().message);
        return script::StarterArg{param.name, {}, std::move(screen.value())};
    }
    if (!param.choices.empty()) {
        const auto picked = std::ranges::find(param.choices, value.as_string(), &script::StarterChoice::label);
        if (picked != param.choices.end()) return script::StarterArg{param.name, picked->value};
        std::string labels;
        for (const script::StarterChoice& c : param.choices) labels += (labels.empty() ? "\"" : ", \"") + c.label + "\"";
        return fail<script::StarterArg>("E_LITERAL_TYPE", "'" + param.name + "' is one of " + labels + ", not " + value.dump());
    }
    if (param.player) {
        const std::string& who = value.as_string();
        if (who != "local" && who != "host") return mismatch("\"local\" or \"host\"");
        lit.bits = who == "host" ? 1 : 0;
    } else if (param.team) {
        const std::string& team = value.as_string();
        if (team != "blue" && team != "orange") return mismatch("\"blue\" or \"orange\"");
        lit.bits = team == "orange" ? 1 : 0;
    } else if (param.type == PinType::Int) {
        if (!value.is_number() || value.as_number() != std::floor(value.as_number())) return mismatch("a whole number");
        lit.bits = static_cast<u64>(static_cast<i64>(value.as_number()));
    } else if (param.type == PinType::Real) {
        if (!value.is_number()) return mismatch("a number");
        const float f = static_cast<float>(value.as_number());
        u32 bits{};
        std::memcpy(&bits, &f, sizeof bits);
        lit.bits = bits;
    } else if (param.item) {
        const std::string&       id   = value.as_string();
        const std::optional<u64> hash = id.starts_with("0x") ? script_asset_of(id) : std::nullopt;
        if (id.empty() || (id.starts_with("0x") && !hash)) return mismatch("a game catalogue item id, as \"rwd_...\" or \"0x<hash>\"");
        lit.bits = hash ? *hash : static_cast<u64>(rad_hash(id));
    } else if (param.actors || param.rows) {
        script::StarterArg arg{param.name, {}};
        for (std::size_t i = 0; i < (value.is_array() ? value.size() : 1); ++i) {
            const Json& handle = value.is_array() ? value[i] : value;
            const Result<const model::Actor*> object = object_for(ctx, param.name, handle);
            if (!object.ok()) return fail_from<script::StarterArg>(object);
            arg.objects.push_back({PinType::Actor, static_cast<u32>(object.value()->id), {}});
        }
        return arg;
    } else if (param.type == PinType::Actor) {
        const Result<const model::Actor*> object = object_for(ctx, param.name, value);
        if (!object.ok()) return fail_from<script::StarterArg>(object);
        lit.bits = static_cast<u32>(object.value()->id);
    } else if (param.type == PinType::Symbol) {
        const std::optional<u64> hash = value.as_string().starts_with("0x") ? script_asset_of(value.as_string()) : std::nullopt;
        if (!hash) return mismatch("an event as \"0x<hash>\"");
        if (!g_mutant_events_unchecked && level_events(ctx.shell).find(*hash) == nullptr) {
            return fail<script::StarterArg>("E_EVENT_UNKNOWN", "'" + param.name + "': " + foundation::id_name(*hash, IdKind::Event) +
                                                                   " is no event the game or this level knows; look one up with "
                                                                   "ec_read {\"k\":\"script\",\"op\":\"events\",\"query\":\"...\"}");
        }
        lit.bits = *hash;
    } else if (param.type == PinType::FixedText) {
        if (value.as_string().empty()) return mismatch("text");
        lit.text = value.as_string();
    } else {
        return fail<script::StarterArg>("E_ARGS", "'" + param.name + "' cannot be given here; set it on the graph after the insert");
    }
    return script::StarterArg{param.name, lit};
}

// `ids` maps the pattern's node ids to the graph's; empty when the gaps already carry graph ids (inserted_status).
Json pattern_status_json(const script::PatternStatus& st, const std::vector<u32>& ids) {
    Json out = Json::object();
    out.set("tier", std::string(script::proof_name(st.tier)));
    out.set("sentence", st.sentence);
    Json gaps = Json::array();
    for (const script::ProofGap& g : st.gaps) {
        Json row = Json::array();
        row.push(static_cast<u64>(ids.empty() ? g.node : g.node >= 1 && g.node <= ids.size() ? ids[g.node - 1] : 0));
        row.push(g.key);
        row.push(g.why);
        gaps.push(std::move(row));
    }
    out.set("gaps", std::move(gaps));
    return out;
}

Result<std::vector<script::StarterArg>> starter_args(const OpContext& ctx, const script::Starter& starter, const std::string& what,
                                                     const Json& params) {
    std::vector<script::StarterArg> given;
    for (std::size_t i = 0; i < params.keys().size(); ++i) {
        const std::string& name  = params.keys()[i];
        const auto         param = std::ranges::find(starter.params, name, &script::StarterParam::name);
        if (param == starter.params.end()) {
            std::string known;
            for (const script::StarterParam& q : starter.params) known += (known.empty() ? "" : ", ") + q.name;
            return fail<std::vector<script::StarterArg>>("E_ARGS", what + " has no parameter '" + name + "'; its parameters are " +
                                                                       (known.empty() ? std::string("none") : known));
        }
        Result<script::StarterArg> arg = pattern_arg(ctx, *param, params.items()[i]);
        if (!arg.ok()) return fail_from<std::vector<script::StarterArg>>(arg);
        given.push_back(std::move(arg.value()));
    }
    return given;
}

Result<OpResult> run_add_pattern(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    const script::StarterLibrary* lib = content_services().starters ? content_services().starters() : nullptr;
    if (lib == nullptr) return failed("E_UNAVAILABLE", "The gamemode patterns are not loaded in this editor");
    const std::string&     key = args["pattern"].as_string();
    const script::Starter* p   = lib->find_pattern(key);
    if (p == nullptr) return failed("E_PATTERN_UNKNOWN", "No pattern \"" + key + "\"; list them with {\"k\":\"script\",\"op\":\"patterns\"}");
    Result<std::vector<script::StarterArg>> args_given = starter_args(ctx, *p, "Pattern " + key, args["params"]);
    if (!args_given.ok()) return fail_from<OpResult>(args_given);
    const std::vector<script::StarterArg>& given = args_given.value();
    float x = 0, y = 0;
    if (const Json& at = args["at"]; at.is_array() && at.size() >= 2) {
        x = static_cast<float>(at[std::size_t{0}].as_number());
        y = static_cast<float>(at[std::size_t{1}].as_number());
    } else {
        for (const script::GraphNode& n : t.graph->nodes) x = std::max(x, n.x + 240.0f);
    }
    const std::string family = g_mutant_pattern_family_from_spec ? ctx.shell.session().mode_spec().family : ui::gamemode::request_family(ctx.shell);
    if (ui::evidence::TemplateGate gate = ui::evidence::template_gate(true, key); !gate.offered && !g_mutant_add_pattern_ungated) {
        return failed(std::string(ui::evidence::kTemplateNotOffered), std::move(gate.why));
    }
    script::PatternInsert ins = g_mutant_add_pattern_ungated ? script::insert_pattern(*lib, *cat, *t.graph, key, family, given, x, y)
                                                             : ui::gamemode::gated_pattern(*lib, *cat, *t.graph, key, family, given, x, y);
    if (!ins.edit.graph) return failed("E_GRAPH_REFUSED", ins.edit.refusal);
    // S3-M3: the placed instance (its parameters and gate), not the template with defaults.
    const script::PatternStatus status = script::inserted_status(*p, *ins.edit.graph, ins.nodes, *cat, ctx.shell.document(),
                                                                 g_mutant_pattern_status_unloaded ? script::ProofLedger::none() : agent_proof_ledger(),
                                                                 &ctx.shell.session().project_events());
    OpResult res;
    Json     value = Json::object();
    Json     nodes = Json::array();
    for (const u32 id : ins.nodes) {
        res.added.push_back(node_handle(t.name, id));
        nodes.push(static_cast<u64>(id));
    }
    value.set("nodes", std::move(nodes));
    value.set("status", pattern_status_json(status, {}));
    res.value_json = value.dump();
    if (status.tier != script::Proof::Proven) res.warnings.push_back(status.sentence);
    return commit(ctx, t, std::move(ins.edit), "Add pattern " + p->title, std::move(res));
}

// SC-09: the Graph file menu's three items. Each goes through the panel's own gate (stock content, the graph's
// derived_from mark until D11, the game's blocks in the written bytes).
Result<OpResult> run_save_pattern(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    const ContentServices& services = content_services();
    if (!services.patterns_folder) return failed("E_UNAVAILABLE", "My patterns are not available in this editor");
    const std::string& title = args["title"].as_string();
    if (title.empty()) return failed("E_ARGS", "graph.save_pattern needs \"title\"");
    AuthoredGraph selection = *t.graph;
    if (const Json& nodes = args["nodes"]; nodes.is_array() && nodes.size() > 0) {
        std::vector<u32> ids;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            Result<u32> id = resolve_node(ctx, t, nodes[i]);
            if (!id.ok()) return fail_from<OpResult>(id);
            ids.push_back(id.value());
        }
        selection = script::copy_nodes(*t.graph, ids);
    }
    if (std::string why = save_pattern_refusal(ctx.shell, t.name, selection); !why.empty()) return failed("E_GRAPH_REFUSED", why);
    if (Status saved = save_pattern(ctx.shell, t.name, selection, services.patterns_folder(), title); !saved.ok()) return fail_status(saved);
    if (services.patterns_saved) services.patterns_saved();
    OpResult res;
    Json value = Json::object();
    value.set("pattern", Json("my:" + title));
    res.value_json = value.dump();
    return res;
}

Result<OpResult> run_export_file(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    (void)cat;
    const std::string& path = args["path"].as_string();
    if (path.empty()) return failed("E_ARGS", "graph.export_file needs \"path\"");
    const Result<std::filesystem::path> file = checked_output_file(path, ".ecgraph", args["replace"].as_bool(false));
    if (!file.ok()) return fail_from<OpResult>(file);
    if (std::string why = export_refusal(ctx.shell, t.name, *t.graph); !why.empty()) return failed("E_GRAPH_REFUSED", why);
    if (ctx.dry_run) return OpResult{};
    // Before the user is asked: a yes is for one write.
    if (const Status ready = game_files_ready(ctx.shell.session().corpus()); !ready.ok()) return fail_status(ready);
    if (const Status may = user_lets_overwrite(ctx, "graph.export_file", file.value()); !may.ok()) return fail_status(may);
    if (Status written = run_graph_export(graph_export(ctx.shell, t.name, *t.graph, file.value())); !written.ok()) return fail_status(written);
    return OpResult{};
}

Result<OpResult> run_import_file(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    const std::string& path = args["path"].as_string();
    if (path.empty()) return failed("E_ARGS", "graph.import_file needs \"path\"");
    const Result<std::filesystem::path> file = checked_local_path(path, "path");
    if (!file.ok()) return fail_from<OpResult>(file);
    float x = 0, y = 0;
    if (const Json& at = args["at"]; at.is_array() && at.size() >= 2) {
        x = static_cast<float>(at[std::size_t{0}].as_number());
        y = static_cast<float>(at[std::size_t{1}].as_number());
    } else {
        for (const script::GraphNode& n : t.graph->nodes) x = std::max(x, n.x + 240.0f);
    }
    Result<ImportedGraph> imported = import_graph(ctx.shell, *cat, *t.graph, file.value(), x, y);
    if (!imported.ok()) return fail_from<OpResult>(imported);
    OpResult res;
    Json     nodes = Json::array();
    for (const u32 id : imported.value().nodes) {
        res.added.push_back(node_handle(t.name, id));
        nodes.push(static_cast<u64>(id));
    }
    Json unresolved = Json::array();
    for (const std::string& name : imported.value().unresolved) {
        unresolved.push(Json(name));
        res.warnings.push_back("No single object named \"" + name + "\" in this map: its inputs are unset");
    }
    Json value = Json::object();
    value.set("nodes", std::move(nodes));
    value.set("unresolved", std::move(unresolved));
    res.value_json = value.dump();
    return commit(ctx, t, std::move(imported.value().edit), "Import graph", std::move(res));
}

Result<OpResult> run_remove_nodes(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    std::vector<u32> ids;
    for (const Json& v : args["nodes"].items()) {
        Result<u32> id = resolve_node(ctx, t, v);
        if (!id.ok()) return fail_from<OpResult>(id);
        ids.push_back(id.value());
    }
    if (ids.empty()) return failed("E_ARGS", "graph.remove_nodes needs nodes");
    OpResult res;
    for (u32 id : ids) res.removed.push_back(node_handle(t.name, id));
    res.changed.push_back(graph_handle(t.name));
    return commit(ctx, t, script::remove_nodes(*t.graph, ids), "Remove nodes", std::move(res));
}

Result<OpResult> run_move_node(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    const Json& at = args["at"];
    if (!at.is_array() || at.size() < 2) return failed("E_ARGS", "graph.move_node needs at:[x,y]");
    return commit(ctx, t, script::move_node(*t.graph, node, static_cast<float>(at[std::size_t{0}].as_number()), static_cast<float>(at[std::size_t{1}].as_number())), "Move node");
}

Result<OpResult> run_connect_exec(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(from, "from");
    NODE_ARG(to, "to");
    Result<u32> exit = exit_ref(*cat, t.graph, from, args["exit"]);
    if (!exit.ok()) return fail_from<OpResult>(exit);
    return commit(ctx, t, script::connect_exec(*t.graph, *cat, from, exit.value(), to), "Connect");
}

Result<OpResult> run_disconnect_exec(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(from, "from");
    Result<u32> exit = exit_ref(*cat, t.graph, from, args["exit"]);
    if (!exit.ok()) return fail_from<OpResult>(exit);
    return commit(ctx, t, script::disconnect_exec(*t.graph, from, exit.value()), "Disconnect");
}

Result<OpResult> run_connect_data(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(from, "from");
    NODE_ARG(to, "to");
    const std::string& out = args["out"].as_string();
    const std::string& in  = args["in"].as_string();
    if (g_mutant_unchecked_connect) {
        AuthoredGraph g = *t.graph;
        g.data.push_back({from, out, to, in});
        return commit(ctx, t, Edit{std::move(g), {}}, "Connect");
    }
    // connect_data's own checks (ports, pin types, cycles) run before anything is submitted; the code only names which kind.
    Edit e = script::connect_data(*t.graph, *cat, from, out, to, in);
    if (!e.graph) {
        const auto port_type = [&](u32 node, const std::string& name, bool output) -> std::optional<script::PinType> {
            for (const script::CatalogPort& p : script::node_ports(*t.graph, *cat, node)) {
                if (p.output == output && p.name == name) return p.type;
            }
            return std::nullopt;
        };
        const std::optional<script::PinType> src = port_type(from, out, true), dst = port_type(to, in, false);
        const char* code = !src || !dst ? "E_PORT_UNKNOWN" : *src != *dst ? "E_PIN_TYPE" : "E_GRAPH_REFUSED";
        return failed(code, e.refusal);
    }
    return commit(ctx, t, std::move(e), "Connect");
}

Result<OpResult> run_disconnect_port(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    const std::string& port = args["port"].as_string();
    const bool fed = std::ranges::any_of(t.graph->data, [&](const script::DataLink& l) { return l.to == node && l.in_port == port; }) ||
                     std::ranges::any_of(t.graph->reads, [&](const script::VariableRead& r) { return r.node == node && r.port == port; });
    if (!fed) {
        const script::GraphNode* n       = t.graph->node(node);
        const bool               literal = n->literals.contains(port);
        const std::vector<script::CatalogPort> ports = script::node_ports(*t.graph, *cat, node);
        if (literal || std::ranges::any_of(ports, [&](const script::CatalogPort& p) { return p.name == port; })) {
            OpResult res;
            res.warnings.push_back(unchanged_note("'" + port + "' has no wire or variable to remove" +
                                                  (literal ? "; its literal stays (graph.set_literal changes it)" : "")));
            return res;
        }
    }
    return commit(ctx, t, script::disconnect_port(*t.graph, node, port), "Disconnect");
}

Result<OpResult> run_set_literal(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    Json lits = Json::object();
    lits.set(args["port"].as_string(), args["value"]);
    OpResult              res;
    Result<AuthoredGraph> g = apply_literals(ctx, *cat, *t.graph, node, lits, res.warnings);
    if (!g.ok()) return fail_from<OpResult>(g);
    if (g.value() == *t.graph) return res;
    return commit(ctx, t, Edit{std::move(g.value()), {}}, "Set value", std::move(res));
}

Result<OpResult> run_add_variable(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    const std::optional<script::VarKind> kind = script::var_kind_from_name(args["kind"].as_string());
    if (!kind) return failed("E_ARGS", "graph.add_variable: unknown kind \"" + args["kind"].as_string() + "\" (int, real, flag, ...)");
    return commit(ctx, t, script::add_variable(*t.graph, args["name"].as_string(), *kind), "Add variable");
}

Result<OpResult> run_remove_variable(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    return commit(ctx, t, script::remove_variable(*t.graph, args["name"].as_string()), "Remove variable");
}

Result<OpResult> run_set_node_variable(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    return commit(ctx, t, script::set_node_variable(*t.graph, *cat, node, args["variable"].as_string()), "Set variable");
}

Result<OpResult> run_connect_variable(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    return commit(ctx, t, script::connect_variable(*t.graph, *cat, args["variable"].as_string(), node, args["port"].as_string()), "Connect variable");
}

Result<OpResult> run_add_event(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    return commit(ctx, t, script::add_event(*t.graph, *cat, node), "Add event");
}

Result<OpResult> run_add_case(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    return commit(ctx, t, script::add_switch_case(*t.graph, *cat, node), "Add case");
}

// The Variables card's Get and Set buttons: a node that reads or writes the variable, at `at` or right of the nodes.
Result<OpResult> run_variable_node(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    if (!args["variable"].is_string() || args["variable"].as_string().empty())
        return failed("E_ARGS", "graph.variable_node: `variable` names one of the graph's variables");
    const std::string variable = args["variable"].as_string();
    const bool        set      = args["set"].as_bool();
    float x = 0.0f, y = 0.0f;
    if (const Json& at = args["at"]; at.is_array() && at.size() >= 2) {
        x = static_cast<float>(at[std::size_t{0}].as_number());
        y = static_cast<float>(at[std::size_t{1}].as_number());
    } else {
        for (const script::GraphNode& n : t.graph->nodes) x = std::max(x, n.x + 240.0f);
    }
    const u32 id = t.graph->next_id();
    OpResult  res;
    res.added.push_back(node_handle(t.name, id));
    res.value_json = R"({"node":)" + std::to_string(id) + "}";
    return commit(ctx, t, script::add_variable_node(*t.graph, *cat, variable, set, x, y), std::string(set ? "Set " : "Get ") + variable, std::move(res));
}

Result<std::size_t> row_index(const Json& v, std::string_view op) {
    if (!v.is_number() || v.as_number() < 0 || v.as_number() > 65535 || v.as_number() != std::floor(v.as_number())) {
        return fail<std::size_t>("E_ARGS", std::string(op) + ": `index` is the row's number, from 0 at the top");
    }
    return static_cast<std::size_t>(v.as_number());
}

// A Switch row's exit button: case `index` (or the default, with no index) leaves by exit ordinal `exit`.
Result<OpResult> run_switch_exit(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    std::optional<std::size_t> k;
    if (!args["index"].is_null()) {
        const Result<std::size_t> row = row_index(args["index"], "graph.switch_exit");
        if (!row.ok()) return fail_from<OpResult>(row);
        k = row.value();
    }
    const Json& exit = args["exit"];
    if (!exit.is_number() || exit.as_number() < 0 || exit.as_number() > 65535 || exit.as_number() != std::floor(exit.as_number()))
        return failed("E_ARGS", "graph.switch_exit: `exit` is the exit's ordinal, from 0");
    return commit(ctx, t, script::set_switch_exit(*t.graph, *cat, node, k, static_cast<u32>(exit.as_number())), k ? "Move case" : "Move default");
}

Result<OpResult> run_remove_event(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    const Result<std::size_t> k = row_index(args["index"], "graph.remove_event");
    if (!k.ok()) return fail_from<OpResult>(k);
    return commit(ctx, t, script::remove_event(*t.graph, *cat, node, k.value()), "Remove event");
}

Result<OpResult> run_remove_case(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    const Result<std::size_t> k = row_index(args["index"], "graph.remove_case");
    if (!k.ok()) return fail_from<OpResult>(k);
    return commit(ctx, t, script::remove_switch_case(*t.graph, *cat, node, k.value()), "Remove case");
}

Result<OpResult> run_connect_play(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(from, "from");
    NODE_ARG(to, "to");
    return commit(ctx, t, script::connect_play(*t.graph, *cat, from, to, args["skip_on_fast_forward"].as_bool()), "Play link");
}

Result<OpResult> run_disconnect_play(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(from, "from");
    NODE_ARG(to, "to");
    return commit(ctx, t, script::disconnect_play(*t.graph, from, to), "Remove play link");
}

Result<OpResult> run_set_clip(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    const Json* given = args.find("clip");
    if (given == nullptr) return failed("E_ARGS", "graph.set_clip needs `clip`: the whole clip as read:script shows it, or null for no clip");
    std::optional<script::NodeClip> clip;
    if (!given->is_null()) {
        std::string why;
        clip = clip_from_json(*given, why);
        if (!clip) return failed("E_ARGS", "graph.set_clip: " + why);
    }
    const char* label = clip ? "Set clip" : "Not a clip";
    return commit(ctx, t, script::set_node_clip(*t.graph, *cat, node, std::move(clip)), label);
}

Result<OpResult> run_set_delayinit(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    NODE_ARG(node, "node");
    if (!args["wait"].is_bool()) return failed("E_ARGS", "graph.set_delayinit needs `wait`: true or false");
    const bool wait = args["wait"].as_bool();
    return commit(ctx, t, script::set_delayinit(*t.graph, *cat, node, wait), wait ? "Wait for delayed init" : "Run without waiting");
}

Result<OpResult> run_create(OpContext& ctx, const Json& args) {
    const std::string& name = args["graph"].as_string();
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!store) return failed("E_UNAVAILABLE", "No level is open");
    if (name.empty() || script_asset_of(name)) return failed("E_ARGS", "graph.create needs a graph name that is not a number");
    if (store->get(name)) return failed("E_EXISTS", "A graph \"" + name + "\" already exists");
    if (Result<keys::MapScopedKey> key = keys::map_scoped(script_map_name(ctx.shell), name); !key.has_value()) return fail_from<OpResult>(key);
    OpResult res;
    res.added.push_back(graph_handle(name));
    return submit_graph(ctx, store, name, nullptr, std::make_shared<const AuthoredGraph>(), "New graph " + name, std::move(res));
}

// The pickers' "New event...": mints "<map>/<name>" into the project. Not an undo step (the editor's mint is not
// either); a dry run only checks the name.
Result<OpResult> run_event_mint(OpContext& ctx, const Json& args) {
    const std::string&     name   = args["name"].as_string();
    script::EventRegistry& events = level_events(ctx.shell);
    if (name.empty()) return failed("E_ARGS", "event.mint needs name");
    const std::string      free   = events.free_local_name(ui::event_mint_map(ctx.shell.session(), events), name);
    if (free != name) {
        return failed("E_EXISTS", "event.mint: \"" + name + "\" is taken or not a valid event name; free: \"" + free + "\"");
    }
    OpResult res;
    if (ctx.dry_run) {
        res.value_json = Json::object().dump();
        return res;
    }
    std::string refusal;
    const u64   hash = ui::mint_project_event(ctx.shell.session(), events, name, refusal);
    if (hash == 0) return failed("E_EVENT_REFUSED", "event.mint: " + refusal);
    Json value = Json::object();
    set_id(value, "event", HexKey(hash, foundation::k0xHex16), IdKind::Event);
    value.set("name", events.find(hash)->name);
    res.value_json = value.dump();
    return res;
}

// The graph panel's "New graph from starter": the starter instantiated with the server gate, as one new graph.
Result<OpResult> run_from_starter(OpContext& ctx, const Json& args) {
    const std::string& name = args["graph"].as_string();
    const std::string& key  = args["starter"].as_string();
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!store) return failed("E_UNAVAILABLE", "No level is open");
    if (name.empty() || script_asset_of(name) || key.empty()) return failed("E_ARGS", "graph.from_starter needs graph (a name that is not a number) and starter");
    if (store->get(name)) return failed("E_EXISTS", "A graph \"" + name + "\" already exists");
    if (Result<keys::MapScopedKey> mk = keys::map_scoped(script_map_name(ctx.shell), name); !mk.has_value()) return fail_from<OpResult>(mk);
    const script::StarterLibrary* lib = content_services().starters ? content_services().starters() : nullptr;
    const script::NodeCatalog*    cat = catalog_or_null();
    if (lib == nullptr || cat == nullptr) return failed("E_UNAVAILABLE", "The starter graphs or the node catalogue are not loaded in this editor");
    const script::Starter* starter = lib->find(key);
    if (starter == nullptr) {
        return failed("E_STARTER_UNKNOWN", "No starter \"" + key + "\"; list them with {\"k\":\"catalog\",\"domain\":\"mode_templates\"}");
    }
    Result<std::vector<script::StarterArg>> given = starter_args(ctx, *starter, "Starter " + key, args["params"]);
    if (!given.ok()) return fail_from<OpResult>(given);
    if (ui::evidence::TemplateGate gate = ui::evidence::template_gate(false, key); !gate.offered) {
        return failed(std::string(ui::evidence::kTemplateNotOffered), std::move(gate.why));
    }
    if (!starter->parts.empty()) {
        // Goal flash: core, room-light shards and objects shards, all attached to the level host (objects uncapped)
        Result<ui::GoalFlashMade> flash = ui::make_goal_flash(ctx.shell, level_events(ctx.shell), *lib, *cat, *starter, name,
                                                              std::move(given.value()), "New graph from starter " + starter->title);
        if (!flash.has_value()) return failed("E_GRAPH_REFUSED", flash.diagnostics().front().message);
        OpResult res;
        res.warnings = flash.value().warnings;
        for (const std::string& graph : flash.value().graphs) res.added.push_back(graph_handle(graph));
        res.value_json = "{\"graphs\":" + std::to_string(flash.value().graphs.size()) + ",\"status\":" + Json(flash.value().status).dump() + "}";
        return res;
    }
    script::Edit made = ui::gamemode::gated_starter(*lib, *cat, key, ui::gamemode::request_family(ctx.shell), given.value());
    if (!made.graph) return failed("E_GRAPH_REFUSED", made.refusal);
    OpResult res;
    for (const script::StarterWarning& w : script::starter_warnings(*starter, given.value())) res.warnings.push_back(w.code + ": " + w.text);
    res.added.push_back(graph_handle(name));
    res.value_json = R"({"nodes":)" + std::to_string(made.graph->nodes.size()) + "}";
    return submit_graph(ctx, store, name, nullptr, std::make_shared<const AuthoredGraph>(std::move(*made.graph)),
                        "New graph from starter " + starter->title, std::move(res));
}

Result<OpResult> run_attach(OpContext& ctx, const Json& args, script::ScriptAttachCommand::Direction dir) {
    Result<Target> target = editable_graph(ctx, args);
    if (!target.ok()) return fail_from<OpResult>(target);
    const model::Document& doc = ctx.shell.document();
    std::optional<ActorId> actor;
    const Json& who = args["actor"];
    if (who.is_null() || who.as_string() == "level_host") {
        actor = script::level_script_owner(doc);
        if (!actor) return failed("E_UNAVAILABLE", script::attach_unavailable(doc));
    } else {
        Result<std::vector<std::string>> handles = resolve_targets(ctx, who, 1);
        if (!handles.ok()) return fail_from<OpResult>(handles);
        Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
        if (!actors.ok()) return fail_from<OpResult>(actors);
        if (actors.value().size() != 1) return failed("E_ARGS", "attach takes one object");
        actor = actors.value().front();
    }
    auto made = script::ScriptAttachCommand::make(doc, *actor, dir, script_map_name(ctx.shell), target.value().name,
                                                  target.value().graph->instance);
    if (!made.has_value()) return fail_from<OpResult>(made);
    const bool attach = dir == script::ScriptAttachCommand::Direction::Attach;
    persist::AuthoredCommand authored{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}};
    if (Status s = ctx.shell.submit_command(std::move(authored), attach ? "Attach script" : "Detach script"); !s.ok()) return fail_status(s);
    OpResult res;
    res.changed.push_back(handle_of(*model::find_actor(ctx.shell.document(), *actor)));
    if (const script::NodeCatalog* catalog = ui::script_catalog(); attach && catalog != nullptr) {
        std::string missing = ui::attached_but_incomplete(*target.value().graph, *catalog, ctx.shell.document());
        if (!missing.empty()) res.warnings.push_back(std::move(missing));
    }
    return res;
}

// S3 6.3: a Custom mode's rules graph is an attached graph's asset; F9 feeds the mode's settings into it.
Result<OpResult> run_set_mode_rules(OpContext& ctx, const Json& args) {
    Result<Target> target = editable_graph(ctx, args);
    if (!target.ok()) return fail_from<OpResult>(target);
    const std::string& name = target.value().name;
    model::mode::ModeSpec spec = ctx.shell.session().mode_spec();
    if (spec.kind != model::mode::ModeKind::Custom) {
        return failed("E_MODE_NOT_CUSTOM", "The level's mode is not Custom, so it has no rules graph; start one with mode.template");
    }
    Result<keys::MapScopedKey> key = keys::map_scoped(script_map_name(ctx.shell), name);
    if (!key.has_value()) return fail_from<OpResult>(key);
    const u64 asset = static_cast<u64>(key.value().hash);
    if (script::script_instances_of(ctx.shell.document(), asset).empty()) {
        return failed("E_NOT_ATTACHED", "Graph \"" + name + "\" runs on no object; attach it to the level host first (graph.attach)");
    }
    spec.rules_graph = asset;
    OpResult res;
    res.changed.push_back(graph_handle(name));
    return settle(ctx.shell.set_mode(std::move(spec), std::nullopt, "Mode rules graph"), std::move(res));
}

Result<OpResult> run_open_stock(OpContext& ctx, const Json& args) {
    const std::optional<u64> asset = script_asset_of(args["asset"].as_string());
    const std::string&       name  = args["graph"].as_string();
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    if (!asset || name.empty()) return failed("E_ARGS", "graph.open_stock needs asset:\"0x<hash>\" and graph:\"<new name>\"");
    if (!store) return failed("E_UNAVAILABLE", "No level is open");
    if (store->get(name)) return failed("E_EXISTS", "A graph \"" + name + "\" already exists");
    const std::optional<ScriptVerdict> v = verdict_of(ctx.shell, *asset);
    if (!v) return failed("E_GRAPH_UNKNOWN", "This level runs no stock script " + foundation::id_name(*asset, IdKind::Script));
    const bool allowed = v->editable || g_mutant_open_unverified;
    if (!allowed || !v->lift || v->lift->graph.empty()) {
        return failed("E_SCRIPT_NOT_EDITABLE", "Script " + foundation::id_name(*asset, IdKind::Script) + " is not editable (" + v->verdict + "): " + v->why);
    }
    Result<persist::AuthoredCommand> opened =
        ui::open_stock_graph_text(ctx.shell.document(), store, *asset, script_map_name(ctx.shell), name, v->lift->graph);
    if (!opened.ok()) return fail_from<OpResult>(opened);
    if (Status s = ctx.shell.submit_command(std::move(opened.value()), "Open " + foundation::id_name(*asset, IdKind::Script) + " as graph"); !s.ok()) return fail_status(s);
    OpResult res;
    res.added.push_back(graph_handle(name));
    return res;
}

Result<OpResult> run_add_comment(OpContext& ctx, const Json& args) {
    GRAPH_OP_PROLOGUE;
    ui::CommentBox box;
    if (const Json& at = args["at"]; at.is_array() && at.size() >= 2) {
        box.x = static_cast<float>(at[std::size_t{0}].as_number());
        box.y = static_cast<float>(at[std::size_t{1}].as_number());
    } else if (g_mutant_comment_at_origin) {
        box.y = 0;
    }
    if (const Json& size = args["size"]; size.is_array() && size.size() >= 2) {
        box.w = static_cast<float>(size[std::size_t{0}].as_number());
        box.h = static_cast<float>(size[std::size_t{1}].as_number());
    }
    const std::string text = args["text"].is_string() ? args["text"].as_string() : std::string(ui::kNewCommentText);
    return commit(ctx, t, script::add_comment(*t.graph, text, box.x, box.y, box.w, box.h), "Add comment");
}

Json refusals_json(const std::vector<script::GraphRefusal>& refusals) {
    Json out = Json::array();
    for (const script::GraphRefusal& r : refusals) {
        Json row = Json::object();
        row.set("node", static_cast<u64>(r.node));
        row.set("code", r.code);
        row.set("message", r.message);
        out.push(std::move(row));
    }
    return out;
}

Result<std::string> read_graph_check(const ReadContext& ctx, const Json& args) {
    const std::string& name = args["graph"].as_string();
    if (name.empty()) return fail<std::string>("E_ARGS", "graph_check needs \"graph\"");
    const std::shared_ptr<script::GraphStore>& store = ctx.shell->session().graphs();
    if (!store) return fail<std::string>("E_UNAVAILABLE", "No level is open");
    const GraphPtr graph = store->get(name);
    if (!graph) return fail<std::string>("E_GRAPH_UNKNOWN", "No graph \"" + name + "\" (stock scripts open with graph.open_stock first)");
    const script::NodeCatalog* cat = catalog_or_null();
    if (cat == nullptr) return fail<std::string>("E_UNAVAILABLE", "The script catalogue is not loaded");
    const ui::GraphCheck check = ui::check_graph(*graph, *cat, ctx.shell->document(), name, &level_events(*ctx.shell));
    Json gaps = Json::array();
    for (const ScriptProofGap& g : check.gaps) {
        Json row = Json::object();
        row.set("node", static_cast<u64>(g.node));
        row.set("key", g.key);
        row.set("why", g.why);
        gaps.push(std::move(row));
    }
    Json out = Json::object();
    out.set("graph", name);
    out.set("ok", check.issues.empty());
    out.set("issues", refusals_json(check.issues));
    out.set("warnings", g_mutant_graph_check_drops_warnings ? Json::array() : refusals_json(check.warnings));
    out.set("proof_known", check.proof_known);
    out.set("proof_gaps", std::move(gaps));
    return out.dump();
}

Result<std::vector<Json>> refuse_entry(const std::string& code, const std::string& message) { return fail<std::vector<Json>>(code, message); }

Status status_fail(std::string code, std::string message) {
    const Result<int> r = fail<int>(std::move(code), std::move(message));
    return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

bool is_spec_key(std::string_view key) {
    return !key.empty() && std::ranges::all_of(key, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

Status only_keys(const Json& entry, const std::string& where, std::initializer_list<std::string_view> allowed) {
    for (const std::string& key : entry.keys()) {
        if (std::ranges::find(allowed, key) != allowed.end()) continue;
        std::string list;
        for (std::string_view a : allowed) list += (list.empty() ? "" : ", ") + std::string(a);
        return status_fail("E_ARGS", where + ": \"" + key + "\" is not a key of this form; the keys are " + list);
    }
    return Status{};
}

Json graph_op(const char* verb, const std::string& graph) {
    Json op = Json::object();
    op.set("op", verb);
    op.set("graph", graph);
    return op;
}

// The spec form, declarative over its keys. `ids` (the last reply's graphs[].ids) names the nodes the spec already
// owns: a key the spec drops is removed, a kept key gets its literals and position set, and the wires out of and into
// kept nodes become exactly the listed ones. Nodes the spec never owned are left alone.
Status compile_spec(const OpContext& ctx, const Json& entry, std::size_t index, const std::string& name, const std::string& where,
                    std::vector<Json>& out) {
    const auto refuse = [](std::string code, std::string message) { return status_fail(std::move(code), std::move(message)); };
    const Json& spec  = entry["spec"];
    const Json& nodes = spec["nodes"];
    if (!spec.is_object() || !nodes.is_object()) return refuse("E_ARGS", where + ".spec needs nodes:{key:{type, at?, lit?}}");
    for (const std::string& key : spec.keys()) {
        if (key != "nodes" && key != "exec" && key != "data" && key != "vars") {
            return refuse("E_ARGS", where + ".spec: \"" + key + "\" is not a spec key; the keys are nodes, exec, data, vars");
        }
    }
    const std::shared_ptr<script::GraphStore>& store    = ctx.shell.session().graphs();
    const GraphPtr                             existing = store ? store->get(name) : nullptr;
    const script::NodeCatalog*                 cat      = catalog_or_null();
    if (cat == nullptr) return refuse("E_UNAVAILABLE", "The script node catalogue files were not found");

    std::map<std::string, u32, std::less<>> kept;
    std::vector<u32>                        removed;
    const Json&                             ids = entry["ids"];
    for (std::size_t i = 0; i < ids.keys().size(); ++i) {
        const std::string& key = ids.keys()[i];
        const Json&        v   = ids.items()[i];
        if (!existing) return refuse("E_GRAPH_UNKNOWN", where + ".ids names nodes, but there is no graph \"" + name + "\"");
        if (!v.is_number() || v.as_number() < 0 || existing->node(static_cast<u32>(v.as_number())) == nullptr) {
            return refuse("E_NODE_UNKNOWN", where + ".ids." + key + ": graph \"" + name + "\" has no node " + v.dump());
        }
        const u32 id = static_cast<u32>(v.as_number());
        if (nodes.find(key)) {
            kept.emplace(key, id);
        } else if (!g_mutant_spec_keeps_dropped) {
            removed.push_back(id);
        }
    }
    const auto is_kept = [&kept](u32 id) { return std::ranges::any_of(kept, [id](const auto& k) { return k.second == id; }); };
    const auto is_removed = [&removed](u32 id) { return std::ranges::find(removed, id) != removed.end(); };
    const auto ref = [&](const Json& key, Json& to) -> Status {
        const std::string& k = key.as_string();
        if (const auto it = kept.find(k); it != kept.end()) {
            to = Json(static_cast<u64>(it->second));
        } else if (nodes.find(k)) {
            to = Json("$" + spec_binding(index, k));
        } else {
            return refuse("E_ARGS", where + ".spec: a wire names \"" + key.dump() + "\", which spec.nodes lacks");
        }
        return Status{};
    };

    struct ExecWire { Json from, exit, to; std::optional<script::ExecLink> link; };
    struct DataWire { Json from, out, to, in; std::optional<script::DataLink> link; };
    std::vector<ExecWire> exec;
    std::vector<DataWire> data;
    for (const Json& w : spec["exec"].items()) {
        if (!w.is_array() || (w.size() != 2 && w.size() != 3)) return refuse("E_ARGS", where + ".spec.exec rows are [from, to] or [from, exit, to]");
        ExecWire& e = exec.emplace_back();
        const Json& to = w[w.size() - 1];
        if (Status s = ref(w[std::size_t{0}], e.from); !s.ok()) return s;
        if (Status s = ref(to, e.to); !s.ok()) return s;
        e.exit = w.size() == 3 ? w[std::size_t{1}] : Json(u64{0});
        if (e.from.is_number() && e.to.is_number()) {
            const u32 from = static_cast<u32>(e.from.as_number());
            Result<u32> exit = exit_ref(*cat, existing, from, e.exit);
            if (!exit.ok()) return Status(std::vector<Diagnostic>(exit.diagnostics().begin(), exit.diagnostics().end()));
            e.link = script::ExecLink{from, exit.value(), static_cast<u32>(e.to.as_number())};
        }
    }
    for (const Json& w : spec["data"].items()) {
        if (!w.is_array() || w.size() != 4) return refuse("E_ARGS", where + ".spec.data rows are [from, out, to, in]");
        DataWire& d = data.emplace_back();
        if (Status s = ref(w[std::size_t{0}], d.from); !s.ok()) return s;
        if (Status s = ref(w[std::size_t{2}], d.to); !s.ok()) return s;
        d.out = w[std::size_t{1}];
        d.in  = w[std::size_t{3}];
        if (d.from.is_number() && d.to.is_number()) {
            d.link = script::DataLink{static_cast<u32>(d.from.as_number()), d.out.as_string(), static_cast<u32>(d.to.as_number()), d.in.as_string()};
        }
    }

    if (!existing) out.push_back(graph_op("graph.create", name));
    if (!removed.empty()) {
        Json op = graph_op("graph.remove_nodes", name);
        Json list = Json::array();
        for (const u32 id : removed) list.push(static_cast<u64>(id));
        op.set("nodes", std::move(list));
        out.push_back(std::move(op));
    }
    if (existing) {
        for (const script::ExecLink& l : existing->links) {
            if (!is_kept(l.from) || is_removed(l.to)) continue;
            if (std::ranges::any_of(exec, [&l](const ExecWire& e) { return e.link && *e.link == l; })) continue;
            Json op = graph_op("graph.disconnect_exec", name);
            op.set("from", static_cast<u64>(l.from));
            op.set("exit", static_cast<u64>(l.exit));
            out.push_back(std::move(op));
        }
        for (const script::DataLink& l : existing->data) {
            if (!is_kept(l.to) || is_removed(l.from)) continue;
            if (std::ranges::any_of(data, [&l](const DataWire& d) { return d.link && *d.link == l; })) continue;
            Json op = graph_op("graph.disconnect_port", name);
            op.set("node", static_cast<u64>(l.to));
            op.set("port", l.in_port);
            out.push_back(std::move(op));
        }
    }
    for (const Json& v : spec["vars"].items()) {
        const std::string& var = v["name"].as_string();
        if (existing && std::ranges::any_of(existing->variables, [&var](const script::GraphVariable& g) { return g.name == var; })) continue;
        Json op = graph_op("graph.add_variable", name);
        op.set("name", var);
        op.set("kind", v["kind"]);
        out.push_back(std::move(op));
    }
    for (std::size_t i = 0; i < nodes.keys().size(); ++i) {
        const std::string& key  = nodes.keys()[i];
        const Json&        node = nodes.items()[i];
        if (!is_spec_key(key)) return refuse("E_ARGS", where + ".spec.nodes: key \"" + key + "\" must be letters, digits and _");
        if (Status s = only_keys(node, where + ".spec.nodes." + key, {"type", "at", "lit"}); !s.ok()) return s;
        if (const auto it = kept.find(key); it != kept.end()) {
            if (node.find("at")) {
                Json op = graph_op("graph.move_node", name);
                op.set("node", static_cast<u64>(it->second));
                op.set("at", node["at"]);
                out.push_back(std::move(op));
            }
            const Json& lit = node["lit"];
            for (std::size_t p = 0; p < lit.keys().size(); ++p) {
                Json op = graph_op("graph.set_literal", name);
                op.set("node", static_cast<u64>(it->second));
                op.set("port", lit.keys()[p]);
                op.set("value", lit.items()[p]);
                out.push_back(std::move(op));
            }
            continue;
        }
        Json op = graph_op("graph.add_node", name);
        op.set("type", node["type"]);
        if (node.find("at")) op.set("at", node["at"]);
        if (node.find("lit")) op.set("lit", node["lit"]);
        op.set("as", "$" + spec_binding(index, key));
        out.push_back(std::move(op));
    }
    for (const ExecWire& e : exec) {
        if (e.link && existing && std::ranges::find(existing->links, *e.link) != existing->links.end()) continue;
        Json op = graph_op("graph.connect_exec", name);
        op.set("from", e.from);
        op.set("exit", e.exit);
        op.set("to", e.to);
        out.push_back(std::move(op));
    }
    for (const DataWire& d : data) {
        if (d.link && existing && std::ranges::find(existing->data, *d.link) != existing->data.end()) continue;
        Json op = graph_op("graph.connect_data", name);
        op.set("from", d.from);
        op.set("out", d.out);
        op.set("to", d.to);
        op.set("in", d.in);
        out.push_back(std::move(op));
    }
    return Status{};
}

// `graphs` entries, three forms: ops {graph, create?, ops:[{op:"add_node", ...}], attach?}; starter {graph, starter,
// params?, ops?, attach?}; spec {graph, spec, ids?, attach?} (compile_spec). Every form takes verify.
Result<std::vector<Json>> compile_graphs(const OpContext& ctx, const Json& graphs) {
    std::vector<Json> out;
    bool              any_spec = false;
    for (std::size_t i = 0; i < graphs.size(); ++i) {
        const Json&        entry = graphs[i];
        const std::string& name  = entry["graph"].as_string();
        const std::string  where = "graphs[" + std::to_string(i) + "]";
        if (name.empty()) return refuse_entry("E_ARGS", where + " needs \"graph\"");
        const bool is_spec = entry.find("spec") != nullptr, is_starter = entry.find("starter") != nullptr;
        if (is_spec && is_starter) return refuse_entry("E_ARGS", where + ": give spec or starter, not both");
        const Status keys_ok = is_spec      ? only_keys(entry, where, {"graph", "spec", "ids", "attach", "verify"})
                               : is_starter ? only_keys(entry, where, {"graph", "starter", "params", "ops", "attach", "verify"})
                                            : only_keys(entry, where, {"graph", "create", "ops", "attach", "verify"});
        if (!keys_ok.ok()) return Result<std::vector<Json>>(std::vector<Diagnostic>(keys_ok.diagnostics().begin(), keys_ok.diagnostics().end()));
        if (const Json& verify = entry["verify"]; !verify.is_null() && verify.as_string() != "check" && verify.as_string() != "generate" &&
                                                  verify.as_string() != "none") {
            return refuse_entry("E_ARGS", where + ".verify is check (the default), generate or none");
        }
        if (is_spec) {
            any_spec = true;
            if (Status s = compile_spec(ctx, entry, i, name, where, out); !s.ok()) {
                return Result<std::vector<Json>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
            }
        } else if (is_starter) {
            Json op = graph_op("graph.from_starter", name);
            op.set("starter", entry["starter"]);
            if (entry.find("params")) op.set("params", entry["params"]);
            out.push_back(std::move(op));
        } else if (entry["create"].as_bool(false)) {
            out.push_back(graph_op("graph.create", name));
        }
        for (const Json& op : entry["ops"].items()) {
            Json copy = op;
            const std::string& verb = op["op"].as_string();
            copy.set("op", verb.starts_with("graph.") ? verb : "graph." + verb);
            copy.set("graph", name);
            out.push_back(std::move(copy));
        }
        if (const Json& attach = entry["attach"]; !attach.is_null()) {
            Json op = graph_op("graph.attach", name);
            op.set("actor", attach);
            out.push_back(std::move(op));
        }
    }
    if (out.empty() && !any_spec) return refuse_entry("E_ARGS", "graphs has no ops");
    return out;
}

void add(std::string name, std::string signature, std::string summary, std::string example,
         std::function<Result<OpResult>(OpContext&, const Json&)> run) {
    OpDef def;
    def.name      = std::move(name);
    def.signature = std::move(signature);
    def.summary   = std::move(summary);
    def.examples  = {std::move(example)};
    def.run       = std::move(run);
    register_op(std::move(def));
}

// Graph comments as entities (WAVE5 W5-AGENTOPS, GUX-53): find / describe / set_fields reach a comment's text, box
// and collapsed state; `delete` removes it. Add stays graph.add_comment.
constexpr std::string_view kCommentPrefix = "gc:";

std::string comment_handle(u32 id, std::string_view graph) { return std::string(kCommentPrefix) + std::to_string(id) + "@" + std::string(graph); }

struct CommentRef {
    u32         id{};
    std::string graph;
};

std::optional<CommentRef> parse_comment_handle(std::string_view handle) {
    if (!handle.starts_with(kCommentPrefix)) return std::nullopt;
    handle.remove_prefix(kCommentPrefix.size());
    const std::size_t at = handle.find('@');
    if (at == std::string_view::npos || at + 1 == handle.size()) return std::nullopt;
    u32 id = 0;
    const auto [end, ec] = std::from_chars(handle.data(), handle.data() + at, id);
    if (ec != std::errc{} || end != handle.data() + at) return std::nullopt;
    return CommentRef{id, std::string(handle.substr(at + 1))};
}

// Graph handles are text forms: a keyed id names an object, never a comment or a node.
std::optional<CommentRef> comment_ref_of(const KeyText& handle) {
    if (const auto text = handle.text_form()) return parse_comment_handle(*text);
    return std::nullopt;
}

// A refused handle as the user sees it: its text, or the object a key names.
std::string handle_shown(const OpContext& ctx, const KeyText& handle) { return ui::shown_key_text(handle, ctx.shell.session().names()); }

const script::GraphComment* find_comment(const AuthoredGraph& g, u32 id) {
    const auto it = std::ranges::find(g.comments, id, &script::GraphComment::id);
    return it == g.comments.end() ? nullptr : &*it;
}

FieldDescriptor comment_field(std::string label, FieldType type, bool editable) {
    FieldDescriptor d;
    d.label    = std::move(label);
    d.type     = type;
    d.editable = editable;
    if (!editable) d.why_readonly = "a comment stays on the graph it was made on";
    return d;
}

class CommentAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "comment"; }
    std::string_view summary() const override {
        return "Comment boxes on the level's script graphs (id \"gc:<n>@<graph>\"): Text, the box (X, Y, Width, Height in canvas units) "
               "and Collapsed, as the Script page draws them. set_fields edits them, one undo step per op; delete {id} removes one. "
               "Add one with graph.add_comment.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor width = comment_field("Width", FieldType::Number, true), height = comment_field("Height", FieldType::Number, true);
        width.range = height.range = std::pair<double, double>{1.0, 100000.0};
        return {comment_field("Graph", FieldType::Text, false), comment_field("Text", FieldType::Text, true), comment_field("X", FieldType::Number, true),
                comment_field("Y", FieldType::Number, true),    std::move(width),                             std::move(height),
                comment_field("Collapsed", FieldType::Bool, true)};
    }
    std::vector<std::string_view> written_labels() const override { return {"Text", "X", "Y", "Width", "Height", "Collapsed"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        // A comment has no place in the world, so a `where` query never matches one.
        if (g_mutant_ops5_comment_adapter_off || scope.shell == nullptr || !scope.unscoped) return;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        if (!store) return;
        for (const std::string& name : store->names()) {
            const GraphPtr g = store->get(name);
            if (!g) continue;
            for (const script::GraphComment& cm : g->comments) {
                if (cm.lane) continue;   // auto layout's lane frames are replaced by the next layout, not edited
                Entity e;
                e.id  = comment_handle(cm.id, name);
                e.key = {cm.id, 0, 0};
                if (!emit(std::move(e))) return;
            }
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view) const override {
        if (g_mutant_ops5_comment_adapter_off || scope.shell == nullptr) return std::nullopt;
        const std::optional<CommentRef> ref = parse_comment_handle(id);
        if (!ref) return std::nullopt;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        const GraphPtr                             g     = store ? store->get(ref->graph) : nullptr;
        if (!g || find_comment(*g, ref->id) == nullptr) return std::nullopt;
        Entity e;
        e.id  = std::string(id);
        e.key = {ref->id, 0, 0};
        return e;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const std::optional<CommentRef> ref = comment_ref_of(e.id);
        if (!ref || scope.shell == nullptr) return {};
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        const GraphPtr                             g     = store ? store->get(ref->graph) : nullptr;
        const script::GraphComment*                cm    = g ? find_comment(*g, ref->id) : nullptr;
        if (cm == nullptr) return {};
        FieldRead out;
        if (d.label == "Graph") out.value = Json(ref->graph);
        else if (d.label == "Text") out.value = Json(cm->text);
        else if (d.label == "X") out.value = Json(static_cast<double>(cm->x));
        else if (d.label == "Y") out.value = Json(static_cast<double>(cm->y));
        else if (d.label == "Width") out.value = Json(static_cast<double>(cm->w));
        else if (d.label == "Height") out.value = Json(static_cast<double>(cm->h));
        else if (d.label == "Collapsed") out.value = Json(cm->collapsed);
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const std::optional<CommentRef> ref = comment_ref_of(e.id);
        if (!ref) return Status(std::vector{agent_error("E_TARGET_UNKNOWN", "No comment \"" + handle_shown(ctx, e.id) + "\"")});
        Json args = Json::object();
        args.set("graph", ref->graph);
        Result<Target> target = editable_graph(ctx, args);
        if (!target.ok()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
        const script::GraphComment* current = find_comment(*target.value().graph, ref->id);
        if (current == nullptr) return Status(std::vector{agent_error("E_TARGET_GONE", "Comment " + comment_handle(ref->id, ref->graph) + " was removed earlier in this batch")});
        script::GraphComment changed = *current;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        value = fields.items()[i];
            if (label.starts_with("$")) continue;
            if (label == "Text") changed.text = value.as_string();
            else if (label == "X") changed.x = static_cast<float>(value.as_number());
            else if (label == "Y") changed.y = static_cast<float>(value.as_number());
            else if (label == "Width") changed.w = static_cast<float>(value.as_number());
            else if (label == "Height") changed.h = static_cast<float>(value.as_number());
            else if (label == "Collapsed") changed.collapsed = value.as_bool();
        }
        const Result<OpResult> done = commit(ctx, target.value(), script::set_comment(*target.value().graph, std::move(changed)), "Edit comment");
        if (!done.ok()) return Status(std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end()));
        return Status{};
    }
};

// Graph nodes as entities (W5-AGENTOPS): X and Y place a node on the canvas, so aligning nodes is one set_fields over
// their ids. A timeline clip node also shows its window and each curve's keys, as the clip band and curve rows edit them.
struct NodeRef {
    std::string graph;
    u32         id{};
};

std::optional<NodeRef> parse_node_handle(std::string_view handle) {
    if (!handle.starts_with("n:")) return std::nullopt;
    handle.remove_prefix(2);
    const std::size_t slash = handle.rfind('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == handle.size()) return std::nullopt;
    const char* const last = handle.data() + handle.size();
    u32 id = 0;
    const auto [end, ec] = std::from_chars(handle.data() + slash + 1, last, id);
    if (ec != std::errc{} || end != last) return std::nullopt;
    return NodeRef{std::string(handle.substr(0, slash)), id};
}

std::optional<NodeRef> node_ref_of(const KeyText& handle) {
    if (const auto text = handle.text_form()) return parse_node_handle(*text);
    return std::nullopt;
}

struct NodeAt {
    GraphPtr                 graph;
    const script::GraphNode* node{};
};

NodeAt node_at(const EntityScope& scope, std::string_view handle) {
    const std::optional<NodeRef> ref = parse_node_handle(handle);
    if (!ref || scope.shell == nullptr) return {};
    const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
    GraphPtr                                   g     = store ? store->get(ref->graph) : nullptr;
    const script::GraphNode*                   n     = g ? g->node(ref->id) : nullptr;
    return {std::move(g), n};
}

NodeAt node_at(const EntityScope& scope, const KeyText& handle) {
    if (const auto text = handle.text_form()) return node_at(scope, *text);
    return {};
}

constexpr std::string_view kKeysPrefix = "Keys ";

FieldDescriptor node_field(std::string label, FieldType type, std::string why_readonly = {}) {
    FieldDescriptor d;
    d.label        = std::move(label);
    d.type         = type;
    d.editable     = why_readonly.empty();
    d.why_readonly = std::move(why_readonly);
    return d;
}

Json key_json(const script::CurveKey& k) {
    Json j = Json::object();
    j.set("frame", Json(static_cast<double>(k.frame)));
    j.set("value", Json(static_cast<double>(k.value)));
    j.set("in", Json(static_cast<double>(k.in_value)));
    j.set("out", Json(static_cast<double>(k.out_value)));
    return j;
}

// A key as the curve rows edit it: its frame (the handle frames follow it), its value, and its in and out values,
// which default to the value (the Ease shape).
script::CurveKey key_from(const Json& j) {
    const float frame = static_cast<float>(j["frame"].as_number()), value = static_cast<float>(j["value"].as_number());
    const float in    = j["in"].is_number() ? static_cast<float>(j["in"].as_number()) : value;
    const float out   = j["out"].is_number() ? static_cast<float>(j["out"].as_number()) : value;
    return {frame, value, frame, in, frame, out};
}

// check_field_writes checked the shape ("keys" units); remove_at indices are checked against this curve here, and
// apply to its keys before the appends.
Status edit_keys(script::ClipCurve& curve, const Json& v) {
    const auto refuse = [&curve](std::string message) {
        return Status(std::vector{agent_error("E_FIELD_RANGE", std::string(kKeysPrefix) + curve.port + ": " + std::move(message))});
    };
    std::vector<script::CurveKey> keys = curve.keys;
    if (v.is_array()) {
        keys.clear();
        for (const Json& k : v.items()) keys.push_back(key_from(k));
    } else {
        std::vector<std::size_t> gone;
        for (const Json& i : v["remove_at"].items()) gone.push_back(static_cast<std::size_t>(i.as_number()));
        std::ranges::sort(gone, std::greater<>());
        if (std::ranges::adjacent_find(gone) != gone.end()) return refuse("remove_at names a key twice");
        for (const std::size_t i : gone) {
            if (i >= keys.size()) return refuse("there is no key " + std::to_string(i) + "; the curve has " + std::to_string(keys.size()));
            keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(i));
        }
        if (!g_mutant_ops6_clip_keys_append_drops) {
            for (const Json& k : v["append"].items()) keys.push_back(key_from(k));
        }
    }
    if (keys.empty()) return refuse("a curve keeps at least one key");
    std::ranges::stable_sort(keys, {}, &script::CurveKey::frame);
    curve.hi   = std::max(curve.hi, keys.back().frame);   // as the curve row's "+ key" widens the frame range
    curve.keys = std::move(keys);
    return Status{};
}

constexpr std::string_view kAnimatePrefix = "Animate ";
constexpr std::string_view kPlaysLabel    = "Plays";
constexpr std::string_view kSkipLabel     = "Skip on fast-forward";

bool is_played(const AuthoredGraph& g, u32 node) {
    return std::ranges::any_of(g.plays, [node](const script::PlayLink& p) { return p.to == node; });
}

bool has_curve(const script::NodeClip& clip, std::string_view port) {
    return std::ranges::any_of(clip.curves, [port](const script::ClipCurve& c) { return c.port == port; });
}

// Wired or reading a variable: the Graph panel offers no Animate there, and clip_problem refuses a curve beside either.
bool port_fed(const AuthoredGraph& g, u32 node, std::string_view port) {
    return std::ranges::any_of(g.data, [&](const script::DataLink& l) { return l.to == node && l.in_port == port; }) ||
           std::ranges::any_of(g.reads, [&](const script::VariableRead& r) { return r.node == node && r.port == port; });
}

// A Play Timeline's Plays or Skip on fast-forward value: node numbers on its own graph, each once.
Result<std::vector<u32>> played_nodes(const AuthoredGraph& g, u32 timeline, std::string_view label, const Json& v) {
    const auto refuse = [label](std::string code, std::string message) {
        return Result<std::vector<u32>>(std::vector{agent_error(std::move(code), std::string(label) + ": " + std::move(message))});
    };
    if (!v.is_array()) return refuse("E_FIELD_TYPE", "takes a list of node numbers on this graph, such as [3, 7]");
    std::vector<u32> out;
    for (const Json& item : v.items()) {
        const double d = item.is_number() ? item.as_number() : -1.0;
        if (!(d >= 0.0 && d <= 4294967295.0 && d == std::floor(d))) return refuse("E_FIELD_TYPE", "takes node numbers (the n of n:<graph>/<n>)");
        const u32 id = static_cast<u32>(d);
        if (id == timeline) return refuse("E_FIELD_RANGE", "a Play Timeline cannot play itself");
        if (g.node(id) == nullptr) return refuse("E_FIELD_RANGE", "there is no node " + std::to_string(id) + " on this graph");
        if (std::ranges::find(out, id) != out.end()) return refuse("E_FIELD_RANGE", "node " + std::to_string(id) + " is listed twice");
        out.push_back(id);
    }
    return out;
}

// The Graph panel's plays wires and their "skip on fast-forward" boxes, one list each. A new wire is appended, as dragging
// one is; a node dropped from Plays loses its skip mark with the wire.
Status edit_plays(AuthoredGraph& g, const script::NodeCatalog& cat, u32 timeline, const Json* plays, const Json* skips) {
    const auto refused = [](std::string code, std::string message) { return Status(std::vector{agent_error(std::move(code), std::move(message))}); };
    std::vector<u32> now, skipping;
    for (const script::PlayLink& p : g.plays) {
        if (p.from != timeline) continue;
        now.push_back(p.to);
        if (p.skip_on_fast_forward) skipping.push_back(p.to);
    }
    std::vector<u32> want = now;
    if (plays != nullptr) {
        Result<std::vector<u32>> listed = played_nodes(g, timeline, kPlaysLabel, *plays);
        if (!listed.ok()) return Status(std::vector<Diagnostic>(listed.diagnostics().begin(), listed.diagnostics().end()));
        want = listed.value();
    }
    const auto wanted = [&want](u32 to) { return std::ranges::find(want, to) != want.end(); };
    if (skips != nullptr) {
        Result<std::vector<u32>> listed = played_nodes(g, timeline, kSkipLabel, *skips);
        if (!listed.ok()) return Status(std::vector<Diagnostic>(listed.diagnostics().begin(), listed.diagnostics().end()));
        skipping = listed.value();
        for (const u32 to : skipping) {
            if (!wanted(to)) return refused("E_FIELD_RANGE", std::string(kSkipLabel) + ": node " + std::to_string(to) + " is not in Plays");
        }
    } else {
        std::erase_if(skipping, [&](u32 to) { return !wanted(to); });
    }
    const auto take = [&g, &refused](Edit edit) {
        if (!edit.graph) return refused("E_GRAPH_REFUSED", edit.refusal);
        g = std::move(*edit.graph);
        return Status{};
    };
    for (const u32 to : now) {
        if (wanted(to)) continue;
        if (Status s = take(script::disconnect_play(g, timeline, to)); !s.ok()) return s;
    }
    for (const u32 to : want) {
        const bool skip = std::ranges::find(skipping, to) != skipping.end();
        const auto link = std::ranges::find_if(g.plays, [&](const script::PlayLink& p) { return p.from == timeline && p.to == to; });
        if (link != g.plays.end() && link->skip_on_fast_forward == skip) continue;
        if (Status s = take(script::connect_play(g, cat, timeline, to, skip)); !s.ok()) return s;
    }
    return Status{};
}

class NodeAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "node"; }
    std::string_view summary() const override {
        return "Nodes on the level's script graphs (id \"n:<graph>/<n>\", as graph ops return them): X and Y on the canvas, so aligning nodes "
               "is one set_fields over their ids ({\"ids\":[...],\"fields\":{\"Y\":0}}). A timeline clip node also has Clip start and Clip end "
               "(seconds) and \"Keys <port>\" per curve, a list of {frame, value, in?, out?}: set it whole, or {\"append\":[...]} / "
               "{\"remove_at\":[index]}. Duplicate nodes with create {from:{copy_of:<node id or ids>}, at?:[x,y]}. A game step a Play "
               "Timeline plays has Clip (true = Make clip, false = Not a clip); a clip has \"Animate <port>\" per number input (true = "
               "Animate). A Play Timeline has Plays and Skip on fast-forward, lists of node numbers on its graph.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {node_field("Graph", FieldType::Text, "a node stays on the graph it was made on"),
                node_field("Type", FieldType::Text, "a node's type is fixed; add a node of the other type instead"), node_field("X", FieldType::Number),
                node_field("Y", FieldType::Number)};
    }
    bool                          fields_vary() const override { return true; }
    std::vector<std::string_view> written_labels() const override { return {"X", "Y", "*"}; }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        // A node has no place in the world, so a `where` query never matches one.
        if (g_mutant_ops6_node_adapter_off || scope.shell == nullptr || !scope.unscoped) return;
        const std::shared_ptr<script::GraphStore>& store = scope.shell->session().graphs();
        if (!store) return;
        for (const std::string& name : store->names()) {
            const GraphPtr g = store->get(name);
            if (!g) continue;
            for (const script::GraphNode& n : g->nodes) {
                Entity e;
                e.id  = node_handle(name, n.id);
                e.key = {n.id, 0, 0};
                if (!emit(std::move(e))) return;
            }
        }
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view) const override {
        if (g_mutant_ops6_node_adapter_off) return std::nullopt;
        const NodeAt at = node_at(scope, id);
        if (at.node == nullptr) return std::nullopt;
        Entity e;
        e.id  = std::string(id);
        e.key = {at.node->id, 0, 0};
        return e;
    }
    std::vector<FieldDescriptor> fields(const EntityScope& scope, const Entity& e) const override {
        std::vector<FieldDescriptor> out = kind_fields();
        const NodeAt                 at  = node_at(scope, e.id);
        if (at.node == nullptr) return out;
        const script::GraphNode&    n    = *at.node;
        const script::NodeCatalog*  cat  = catalog_or_null();
        const script::NodeTypeInfo* info = cat ? cat->find(n.type) : nullptr;
        if (info != nullptr && info->role == script::NodeRole::PlayTimeline) {
            FieldDescriptor plays = node_field(std::string(kPlaysLabel), FieldType::Text), skip = node_field(std::string(kSkipLabel), FieldType::Text);
            plays.units = skip.units = "nodes";
            out.push_back(std::move(plays));
            out.push_back(std::move(skip));
            return out;
        }
        if (info != nullptr && info->role == script::NodeRole::Bind && !info->is_expression) {
            out.push_back(n.clip || is_played(*at.graph, n.id)
                              ? node_field("Clip", FieldType::Bool)
                              : node_field("Clip", FieldType::Bool,
                                           "a step becomes a timeline clip once a Play Timeline plays it; add its number to that Play Timeline's Plays first"));
        }
        if (!n.clip) return out;
        FieldDescriptor start = node_field("Clip start", FieldType::Number), end = node_field("Clip end", FieldType::Number);
        start.units = end.units = "s";
        start.range = end.range = std::pair<double, double>{0.0, 86400.0};
        out.push_back(std::move(start));
        out.push_back(std::move(end));
        for (const script::ClipCurve& c : n.clip->curves) {
            FieldDescriptor keys = node_field(std::string(kKeysPrefix) + c.port, FieldType::Text);
            keys.units = "keys";
            out.push_back(std::move(keys));
        }
        if (cat == nullptr) return out;
        for (const script::CatalogPort& p : script::node_ports(*at.graph, *cat, n.id)) {
            if (p.output || p.type != script::PinType::Real) continue;
            std::string label = std::string(kAnimatePrefix) + p.name;
            out.push_back(has_curve(*n.clip, p.name) || !port_fed(*at.graph, n.id, p.name)
                              ? node_field(std::move(label), FieldType::Bool)
                              : node_field(std::move(label), FieldType::Bool, "'" + p.name + "' is wired or reads a variable; unlink it, then animate it"));
        }
        return out;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const NodeAt at = node_at(scope, e.id);
        if (at.node == nullptr) return {};
        const script::GraphNode& n = *at.node;
        FieldRead out;
        std::string_view label;
        if (const auto text = d.label.text_form()) label = *text;
        if (d.label == "Graph") out.value = Json(node_ref_of(e.id)->graph);
        else if (d.label == "Type") out.value = Json(n.type);
        else if (d.label == "X") out.value = Json(static_cast<double>(n.x));
        else if (d.label == "Y") out.value = Json(static_cast<double>(n.y));
        else if (d.label == "Clip") out.value = Json(n.clip.has_value());
        else if (d.label == kPlaysLabel || d.label == kSkipLabel) {
            Json played = Json::array();
            for (const script::PlayLink& p : at.graph->plays) {
                if (p.from == n.id && (d.label == kPlaysLabel || p.skip_on_fast_forward)) played.push(Json(static_cast<u64>(p.to)));
            }
            out.value = std::move(played);
        }
        else if (n.clip && label.starts_with(kAnimatePrefix)) out.value = Json(has_curve(*n.clip, label.substr(kAnimatePrefix.size())));
        else if (n.clip && d.label == "Clip start") out.value = Json(static_cast<double>(n.clip->start_us) / 1e6);
        else if (n.clip && d.label == "Clip end") out.value = Json(static_cast<double>(n.clip->end_us) / 1e6);
        else if (n.clip && label.starts_with(kKeysPrefix)) {
            const std::string_view port = label.substr(kKeysPrefix.size());
            for (const script::ClipCurve& c : n.clip->curves) {
                if (c.port != port) continue;
                Json keys = Json::array();
                for (const script::CurveKey& k : c.keys) keys.push(key_json(k));
                out.value = std::move(keys);
            }
        }
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        const auto refused = [](std::string code, std::string message) { return Status(std::vector{agent_error(std::move(code), std::move(message))}); };
        const std::optional<NodeRef> ref = node_ref_of(e.id);
        if (!ref) return refused("E_TARGET_UNKNOWN", "No node \"" + handle_shown(ctx, e.id) + "\"");
        const std::string handle = node_handle(ref->graph, ref->id);
        Json args = Json::object();
        args.set("graph", ref->graph);
        Result<Target> target = editable_graph(ctx, args);
        if (!target.ok()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
        const Target&            t = target.value();
        const script::GraphNode* n = t.graph->node(ref->id);
        if (n == nullptr) return refused("E_TARGET_GONE", "Node " + handle + " was removed earlier in this batch");
        float                                                  x = n->x, y = n->y;
        std::optional<script::NodeClip>                        clip      = n->clip;
        const Json*                                            clip_flag = nullptr;
        const Json*                                            plays     = nullptr;
        const Json*                                            skips     = nullptr;
        std::vector<std::pair<std::string_view, const Json*>> clip_edits, animate;
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        value = fields.items()[i];
            if (label == "X") x = static_cast<float>(value.as_number());
            else if (label == "Y") y = static_cast<float>(value.as_number());
            else if (label == "Clip") clip_flag = &value;
            else if (label == kPlaysLabel) plays = &value;
            else if (label == kSkipLabel) skips = &value;
            else if (label.starts_with(kAnimatePrefix)) animate.emplace_back(std::string_view(label).substr(kAnimatePrefix.size()), &value);
            else if (label == "Clip start" || label == "Clip end" || label.starts_with(kKeysPrefix)) clip_edits.emplace_back(label, &value);
        }
        const script::NodeCatalog* cat = catalog_or_null();
        if (cat == nullptr && (clip_flag != nullptr || plays != nullptr || skips != nullptr || !clip_edits.empty() || !animate.empty())) {
            return refused("E_UNAVAILABLE", "The script node catalogue files were not found");
        }
        AuthoredGraph after     = *t.graph;
        std::string   clip_step = "Edit clip";
        if (clip_flag != nullptr && clip_flag->as_bool() != clip.has_value()) {
            if (clip_flag->as_bool()) {
                if (!is_played(*t.graph, ref->id)) {
                    return refused("E_FIELD_RANGE", "Node " + handle + " becomes a timeline clip once a Play Timeline plays it; add " + std::to_string(ref->id) +
                                                        " to that Play Timeline's Plays first");
                }
                if (!g_mutant_ops6_make_clip_off) clip = script::NodeClip{0, 1000000, 1000000, 30.0f, {}};   // the Graph panel's Make clip
                clip_step = "Make clip";
            } else {
                if (!g_mutant_ops6_not_a_clip_keeps) clip.reset();
                clip_step = "Not a clip";
            }
        }
        if (!clip && (!clip_edits.empty() || !animate.empty())) {
            return refused("E_FIELD_RANGE", "Node " + handle + " is not a timeline clip, so it has no window, keys or curves; set Clip true first");
        }
        bool window_changed = false;
        for (const auto& [label, value] : clip_edits) {
            if (label == "Clip start") clip->start_us = std::llround(value->as_number() * 1e6), window_changed = true;
            else if (label == "Clip end") clip->end_us = std::llround(value->as_number() * 1e6), window_changed = true;
            else {
                const std::string_view port  = label.substr(kKeysPrefix.size());
                const auto             curve = std::ranges::find(clip->curves, port, &script::ClipCurve::port);
                if (curve == clip->curves.end()) return refused("E_FIELD_UNKNOWN", "Node " + handle + " has no curve on \"" + std::string(port) + "\"");
                if (Status s = edit_keys(*curve, *value); !s.ok()) return s;
            }
        }
        if (window_changed) clip->length_us = clip->end_us - clip->start_us;   // as the clip band's window edit sets it
        for (const auto& [port, value] : animate) {
            if (value->as_bool() == has_curve(*clip, port)) continue;
            if (!value->as_bool()) {
                return refused("E_FIELD_RANGE", "Node " + handle + " keeps its curve on \"" + std::string(port) + "\" while it is a clip: edit it with \"" +
                                                    std::string(kKeysPrefix) + std::string(port) + "\", or set Clip false to drop every curve");
            }
            if (g_mutant_ops6_animate_off) continue;
            // The Graph panel's Animate: a flat curve over the window at the port's literal, which the curve replaces.
            script::GraphNode& animated   = *after.node(ref->id);
            const auto         lit    = animated.literals.find(std::string(port));
            const float        now    = lit == animated.literals.end() ? 0.0f : std::bit_cast<float>(static_cast<u32>(lit->second.bits));
            const float        last   = static_cast<float>(static_cast<double>(clip->end_us - clip->start_us) * clip->fps / 1e6);
            clip->curves.push_back({std::string(port), 0.0f, last, {{0.0f, now, 0.0f, now, 0.0f, now}, {last, now, last, now, last, now}}});
            if (lit != animated.literals.end()) animated.literals.erase(lit);
            clip_step = "Animate";
        }
        if ((plays != nullptr || skips != nullptr) && !g_mutant_ops6_plays_off) {
            if (Status s = edit_plays(after, *cat, ref->id, plays, skips); !s.ok()) return s;
        }
        const bool clip_changed  = clip != n->clip;
        const bool plays_changed = after.plays != t.graph->plays;
        const bool moved         = x != n->x || y != n->y;
        if (!moved && !clip_changed && !plays_changed) return Status{};
        if (moved) {
            Edit edit = script::move_node(after, ref->id, x, y);
            if (!edit.graph) return refused("E_GRAPH_REFUSED", edit.refusal);
            after = std::move(*edit.graph);
        }
        if (clip_changed) {
            Edit edit = script::set_node_clip(after, *cat, ref->id, std::move(clip));
            if (!edit.graph) return refused("E_GRAPH_REFUSED", edit.refusal);
            after = std::move(*edit.graph);
        }
        const std::string step = clip_changed ? clip_step : plays_changed ? "Plays" : "Move node";
        const Result<OpResult> done = submit_graph(ctx, t.store, t.name, t.graph, std::make_shared<const AuthoredGraph>(std::move(after)), step, {});
        if (!done.ok()) return Status(std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end()));
        return Status{};
    }
};

const bool comments_registered = [] {
    register_entity_adapter(std::make_unique<CommentAdapter>());
    register_entity_adapter(std::make_unique<NodeAdapter>());
    return true;
}();

const bool registered = [] {
    add("graph.create", "graph.create {graph}", "A new, empty script graph.", R"({"op":"graph.create","graph":"end_after_120s"})", run_create);
    add("graph.from_starter", "graph.from_starter {graph, starter, params?:{name: value}}",
        "A new graph from a gamemode starter (catalog mode_templates), server gate included, as the panel's New graph from starter.",
        R"({"op":"graph.from_starter","graph":"rules","starter":"round_timer","params":{"seconds":300}})", run_from_starter);
    add("event.mint", "event.mint {name}", "A new named event of this map (send it with a graph, listen with OnEvent); returns its hash.",
        R"({"op":"event.mint","name":"bonus_round"})", run_event_mint);
    add("graph.add_node", "graph.add_node {graph, type, at?:[x,y], lit?:{port: value}, as?}",
        "Adds a palette node (types from the script catalog read) with literals; $as names it for later ops.",
        R"({"op":"graph.add_node","graph":"g","type":"DelayNode","lit":{"time":120},"as":"$wait"})", run_add_node);
    add("graph.add_pattern", "graph.add_pattern {graph, pattern, params?:{name: value}, at?:[x,y], as?}",
        "Inserts a gamemode pattern (script patterns read) as one step; returns its nodes and proof status; $as.<k> is its node k.",
        R"({"op":"graph.add_pattern","graph":"g","pattern":"round_timer_end","params":{"seconds":300},"as":"$timer"})", run_add_pattern);
    add("graph.save_pattern", "graph.save_pattern {graph, title, nodes?:[node]}",
        "Saves the nodes (default: the whole graph) to My patterns, as the panel's Save as my pattern...; then graph.add_pattern takes my:<title>.",
        R"({"op":"graph.save_pattern","graph":"g","title":"Gate opener","nodes":[3,4]})", run_save_pattern);
    add("graph.export_file", "graph.export_file {graph, path, replace?}",
        "Writes the graph to an .ecgraph file (objects by name), as the panel's Export graph...; refused for stock or stock-derived graphs. "
        "E_BUSY {retry_after} while the editor reads the game's files to compare with (minutes the first time on a PC, else seconds after each start).",
        R"({"op":"graph.export_file","graph":"g","path":"D:\\graphs\\gate.ecgraph"})", run_export_file);
    add("graph.import_file", "graph.import_file {graph, path, at?:[x,y]}",
        "Inserts an .ecgraph file into the graph with fresh ids, as the panel's Import graph...; lists the object names this map lacks.",
        R"({"op":"graph.import_file","graph":"g","path":"D:\\graphs\\gate.ecgraph","at":[0,400]})", run_import_file);
    add("graph.remove_nodes", "graph.remove_nodes {graph, nodes:[node]}", "Removes nodes and their wires.",
        R"({"op":"graph.remove_nodes","graph":"g","nodes":[4]})", run_remove_nodes);
    add("graph.move_node", "graph.move_node {graph, node, at:[x,y]}", "Moves a node on the canvas.",
        R"({"op":"graph.move_node","graph":"g","node":3,"at":[400,0]})", run_move_node);
    add("graph.connect_exec", "graph.connect_exec {graph, from, exit?:ordinal|true|false|body|done|default, to}",
        "Wires an exit to the next step.", R"({"op":"graph.connect_exec","graph":"g","from":"$start","exit":0,"to":"$wait"})", run_connect_exec);
    add("graph.disconnect_exec", "graph.disconnect_exec {graph, from, exit}", "Removes an exit's wire.",
        R"({"op":"graph.disconnect_exec","graph":"g","from":1,"exit":0})", run_disconnect_exec);
    add("graph.connect_data", "graph.connect_data {graph, from, out, to, in}",
        "Wires a value output into an input; pin types are checked first (E_PIN_TYPE).",
        R"({"op":"graph.connect_data","graph":"g","from":5,"out":"value_out","to":4,"in":"a"})", run_connect_data);
    add("graph.disconnect_port", "graph.disconnect_port {graph, node, port}", "Removes the wire into an input.",
        R"({"op":"graph.disconnect_port","graph":"g","node":4,"port":"a"})", run_disconnect_port);
    add("graph.set_literal", "graph.set_literal {graph, node, port, value}",
        "Sets an input's literal (int, real, bool, text, symbol \"0x..\", object handle or \"none\"); a constant vector "
        "argument or Set Variable value takes one real per component port (\"spot.y\").",
        R"({"op":"graph.set_literal","graph":"g","node":2,"port":"time","value":30})", run_set_literal);
    add("graph.add_variable", "graph.add_variable {graph, name, kind}", "Adds a graph variable.",
        R"({"op":"graph.add_variable","graph":"g","name":"count","kind":"int"})", run_add_variable);
    add("graph.remove_variable", "graph.remove_variable {graph, name}", "Removes a graph variable.",
        R"({"op":"graph.remove_variable","graph":"g","name":"count"})", run_remove_variable);
    add("graph.set_node_variable", "graph.set_node_variable {graph, node, variable}", "Points a Get/Set Variable node at a variable.",
        R"({"op":"graph.set_node_variable","graph":"g","node":6,"variable":"count"})", run_set_node_variable);
    add("graph.connect_variable", "graph.connect_variable {graph, variable, node, port}", "Feeds a variable into an input.",
        R"({"op":"graph.connect_variable","graph":"g","variable":"count","node":4,"port":"a"})", run_connect_variable);
    add("graph.add_event", "graph.add_event {graph, node}", "Adds a listener row to an On Event node.",
        R"({"op":"graph.add_event","graph":"g","node":1})", run_add_event);
    add("graph.add_case", "graph.add_case {graph, node}", "Adds a case exit to a Switch node, as its + Case button does.",
        R"({"op":"graph.add_case","graph":"g","node":3})", run_add_case);
    add("graph.switch_exit", "graph.switch_exit {graph, node, index?, exit}",
        "Sets which exit a Switch case (index) or its default (no index) leaves by, as the row's exit button does.",
        R"({"op":"graph.switch_exit","graph":"g","node":3,"exit":1})", run_switch_exit);
    add("graph.variable_node", "graph.variable_node {graph, variable, set?, at?:[x,y]}",
        "Adds a node that reads the variable (set: true writes it), as the Variables card's Get and Set buttons do.",
        R"({"op":"graph.variable_node","graph":"g","variable":"count","set":true})", run_variable_node);
    add("graph.remove_event", "graph.remove_event {graph, node, index}", "Removes an On Event listener row (from 0).",
        R"({"op":"graph.remove_event","graph":"g","node":1,"index":1})", run_remove_event);
    add("graph.remove_case", "graph.remove_case {graph, node, index}", "Removes a Switch case (from 0).",
        R"({"op":"graph.remove_case","graph":"g","node":3,"index":0})", run_remove_case);
    add("graph.connect_play", "graph.connect_play {graph, from, to, skip_on_fast_forward?}", "A Play Timeline starts a thread at a step.",
        R"({"op":"graph.connect_play","graph":"g","from":2,"to":5})", run_connect_play);
    add("graph.disconnect_play", "graph.disconnect_play {graph, from, to}", "Removes a Play Timeline's link to a step.",
        R"({"op":"graph.disconnect_play","graph":"g","from":2,"to":5})", run_disconnect_play);
    add("graph.set_clip", "graph.set_clip {graph, node, clip|null}",
        "Sets a played step's whole timeline clip in read:script's full-detail shape (curves' keys included); null: not a clip.",
        R"({"op":"graph.set_clip","graph":"g","node":5,"clip":{"start_us":0,"end_us":2000000,"curves":[{"port":"x","keys":[{"frame":0,"value":0},{"frame":30,"value":1}]}]}})",
        run_set_clip);
    add("graph.set_delayinit", "graph.set_delayinit {graph, node, wait}", "The node's Wait for delayed init checkbox.",
        R"({"op":"graph.set_delayinit","graph":"g","node":4,"wait":true})", run_set_delayinit);
    add("graph.attach", "graph.attach {graph, actor?:handle|\"level_host\"}", "Runs the graph on an object (default: the level's script host).",
        R"({"op":"graph.attach","graph":"g","actor":"level_host"})",
        [](OpContext& ctx, const Json& args) { return run_attach(ctx, args, script::ScriptAttachCommand::Direction::Attach); });
    add("graph.detach", "graph.detach {graph, actor?}", "Stops an object running the graph.",
        R"({"op":"graph.detach","graph":"g","actor":"level_host"})",
        [](OpContext& ctx, const Json& args) { return run_attach(ctx, args, script::ScriptAttachCommand::Direction::Detach); });
    add("graph.set_mode_rules", "graph.set_mode_rules {graph}",
        "Makes an attached graph the Custom mode's rules graph (the mode's settings feed it).",
        R"({"op":"graph.set_mode_rules","graph":"round_timer"})", run_set_mode_rules);
    add("graph.open_stock", "graph.open_stock {asset, graph}",
        "Opens a stock script as an editable graph; only for verdict equivalent (refused with the reason otherwise).",
        R"({"op":"graph.open_stock","asset":"0x08317e89cc3ae611","graph":"arena_rules"})", run_open_stock);
    add("graph.add_comment", "graph.add_comment {graph, text?, at?:[x,y], size?:[w,h]}",
        "Adds a comment box to the canvas; defaults as the panel's Comment button (\"Comment\" above the origin).",
        R"({"op":"graph.add_comment","graph":"g","text":"Round timer","at":[0,-120]})", run_add_comment);
    ReadKindDef check;
    check.kind        = "graph_check";
    check.signature   = "graph_check {graph}";
    check.summary     = "The Script page's Check: issues that block the compile, warnings, and proof gaps (unchecked nodes) of one open graph.";
    check.examples    = {R"({"k":"graph_check","graph":"round_timer"})"};
    check.main_thread = true;
    check.run         = read_graph_check;
    register_read_kind(std::move(check));
    register_graphs_compiler(compile_graphs);
    return true;
}();

}  // namespace

std::optional<Result<OpResult>> delete_graph_comments(OpContext& ctx, const Json& ids) {
    std::vector<std::string> handles;
    if (ids.is_string()) handles.push_back(ids.as_string());
    else if (ids.is_array()) {
        for (const Json& id : ids.items()) handles.push_back(id.is_string() ? id.as_string() : std::string());
    }
    const auto is_comment = [](const std::string& h) { return h.starts_with(kCommentPrefix); };
    if (g_mutant_ops5_comment_adapter_off || handles.empty() || std::ranges::none_of(handles, is_comment)) return std::nullopt;
    if (!std::ranges::all_of(handles, is_comment)) return failed("E_ARGS", "delete: delete graph comments and objects in separate ops");
    std::map<std::string, std::vector<u32>> by_graph;
    for (const std::string& h : handles) {
        const std::optional<CommentRef> ref = parse_comment_handle(h);
        if (!ref) return failed("E_TARGET_UNKNOWN", "delete: \"" + h + "\" is not a comment id (gc:<n>@<graph>)");
        by_graph[ref->graph].push_back(ref->id);
    }
    OpResult result;
    for (const auto& [graph, comment_ids] : by_graph) {
        Json args = Json::object();
        args.set("graph", graph);
        Result<Target> target = editable_graph(ctx, args);
        if (!target.ok()) return fail_from<OpResult>(target);
        GraphPtr after = target.value().graph;
        for (const u32 id : comment_ids) {
            if (find_comment(*after, id) == nullptr) return failed("E_TARGET_UNKNOWN", "delete: graph \"" + graph + "\" has no comment " + std::to_string(id));
            Edit removed = script::remove_comment(*after, id);
            if (!removed.graph) return failed("E_GRAPH_REFUSED", removed.refusal);
            after = std::make_shared<const AuthoredGraph>(std::move(*removed.graph));
            result.removed.push_back(comment_handle(id, graph));
        }
        Result<OpResult> submitted = submit_graph(ctx, target.value().store, graph, target.value().graph, std::move(after), "Delete comment", {});
        if (!submitted.ok()) return submitted;
    }
    result.resolved = static_cast<u32>(handles.size());
    return result;
}

std::optional<Result<OpResult>> copy_graph_nodes(OpContext& ctx, const Json& from, const Json& at) {
    std::vector<std::string> handles;
    if (from.is_string()) handles.push_back(from.as_string());
    else if (from.is_array()) {
        for (const Json& h : from.items()) handles.push_back(h.is_string() ? h.as_string() : std::string());
    }
    const auto is_node = [](const std::string& h) { return parse_node_handle(h).has_value(); };
    if (g_mutant_ops6_node_copy_off || handles.empty() || std::ranges::none_of(handles, is_node)) return std::nullopt;
    if (!std::ranges::all_of(handles, is_node)) return failed("E_ARGS", "copy_of: copy graph nodes and objects in separate ops");
    std::string      graph;
    std::vector<u32> ids;
    for (const std::string& h : handles) {
        const NodeRef ref = *parse_node_handle(h);
        if (graph.empty()) graph = ref.graph;
        if (ref.graph != graph) return failed("E_ARGS", "copy_of: the nodes are on different graphs; copy each graph's nodes in its own op");
        ids.push_back(ref.id);
    }
    Json args = Json::object();
    args.set("graph", graph);
    Result<Target> target = editable_graph(ctx, args);
    if (!target.ok()) return fail_from<OpResult>(target);
    const Target& t = target.value();
    for (const u32 id : ids) {
        if (t.graph->node(id) == nullptr) return failed("E_NODE_UNKNOWN", "Graph \"" + graph + "\" has no node " + std::to_string(id));
    }
    const AuthoredGraph clip = script::copy_nodes(*t.graph, ids);
    if (clip.nodes.empty()) return failed("E_GRAPH_REFUSED", "copy_of: stock-kept nodes stay on their graph (their ids are the game's), so nothing is copied");
    float x = 0.0f, y = 0.0f;
    if (at.is_null()) {
        float left = FLT_MAX, top = FLT_MAX;
        for (const script::GraphNode& n : clip.nodes) left = std::min(left, n.x), top = std::min(top, n.y);
        x = left + 40.0f, y = top + 40.0f;
    } else if (at.is_array() && at.size() >= 2 && at[std::size_t{0}].is_number() && at[std::size_t{1}].is_number()) {
        x = static_cast<float>(at[std::size_t{0}].as_number()), y = static_cast<float>(at[std::size_t{1}].as_number());
    } else {
        return failed("E_ARGS", "copy_of: `at` is the copy's top-left [x,y] on the canvas; leave it out for Duplicate's offset");
    }
    std::vector<u32> added;
    Edit             pasted = script::paste_nodes(*t.graph, clip, x, y, &added);
    OpResult         res;
    for (const u32 id : added) {
        if (pasted.graph && pasted.graph->node(id) != nullptr) res.added.push_back(node_handle(graph, id));
    }
    res.changed.push_back(graph_handle(graph));
    return commit(ctx, t, std::move(pasted), "Duplicate nodes", std::move(res));
}

}  // namespace echo::agent
