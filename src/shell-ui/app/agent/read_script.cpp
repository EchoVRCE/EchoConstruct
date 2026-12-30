// MCP_DESIGN 10.1: ec_read kind `script`. Graphs are read from the GraphStore's immutable snapshots
// (shared_ptr<const AuthoredGraph>); nothing here runs unless a read asks.

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include <echo/scripting/port_roles.hpp>
#include <echo/scripting/server_inputs.hpp>
#include <ui/light_label.hpp>
#include <ui/preflight.hpp>
#include <ui/evidence_gate.hpp>

#include "content.hpp"
#include "op_registry.hpp"
#include "json_util.hpp"
#include "script_graphs.hpp"

namespace echo::agent {

namespace {

using script::AuthoredGraph;
using script::NodeTypeInfo;

constexpr const char* kRoleNames[] = {"bind",          "expression",   "on_start",      "on_initialize", "on_event",  "branch",
                                      "set_variable",  "get_variable", "send_event",    "operator",      "pass_through", "end",
                                      "function_entry", "call_function", "play_timeline", "call_external", "wait_until", "switch",
                                      "fork",          "while",        "set_param",     "for_loop"};

std::string role_name(script::NodeRole r) {
    const auto i = static_cast<std::size_t>(r);
    return i < std::size(kRoleNames) ? kRoleNames[i] : "unknown";
}

Result<std::string> refused(std::string code, std::string message) {
    return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

std::size_t page_limit(const Json& args, std::size_t fallback) {
    return static_cast<std::size_t>(std::clamp(args["limit"].as_number(static_cast<double>(fallback)), 1.0, 200.0));
}

// The nodes the editor's Add menu places: every game type (uncompilable ones carry their export refusal),
// no Raw stand-ins. include_unsupported:false narrows to what exports today.
bool offered(const NodeTypeInfo& e, bool include_unsupported) {
    if (!script::placeable(e)) return false;
    if (g_mutant_palette_intrinsics && !e.category.empty()) return false;
    return include_unsupported || e.unsupported.empty();
}

Json ports_json(const NodeTypeInfo& e, bool outputs) {
    Json list = Json::array();
    for (const script::CatalogPort& p : e.ports) {
        if (p.output == outputs) list.push(p.name + ":" + std::string(script::pin_type_name(p.type)));
    }
    return list;
}

std::string proof_of(const NodeTypeInfo& e, const script::ProofLedger& ledger) {
    return std::string(script::proof_name(script::node_type_proof(e, ledger)));
}

Result<std::string> read_catalog(const script::NodeCatalog& cat, const Json& args) {
    const std::string& query               = args["query"].as_string();
    const bool         include_unsupported = args["include_unsupported"].as_bool(true);
    const std::string& want_proof          = args["proof"].as_string();
    if (!want_proof.empty() && want_proof != "proven" && want_proof != "unchecked" && want_proof != "engine_read" && want_proof != "unavailable") {
        return refused("E_ARGS", "catalog proof filter is proven, unchecked, engine_read or unavailable");
    }
    const script::ProofLedger& ledger = agent_proof_ledger();
    std::vector<const NodeTypeInfo*> found;
    if (query.empty()) {
        for (const NodeTypeInfo& e : cat.entries()) found.push_back(&e);
    } else {
        found = cat.search(query, cat.entries().size());
    }
    std::erase_if(found, [&](const NodeTypeInfo* e) {
        return !offered(*e, include_unsupported) || (!want_proof.empty() && proof_of(*e, ledger) != want_proof);
    });

    const std::size_t start = std::min(found.size(), static_cast<std::size_t>(args["cursor"].as_number(0)));
    const std::size_t end   = std::min(found.size(), start + page_limit(args, 50));
    Json rows = Json::array();
    for (std::size_t i = start; i < end; ++i) {
        const NodeTypeInfo& e = *found[i];
        Json row = Json::array();
        row.push(e.name);
        row.push(e.friendly);
        row.push(e.category);
        row.push(role_name(e.role));
        row.push(ports_json(e, false));
        row.push(ports_json(e, true));
        row.push(static_cast<u64>(e.exits.size()));
        row.push(proof_of(e, ledger));
        if (!e.unsupported.empty()) row.push(e.unsupported + " " + std::string(script::kUncompilableNote));
        rows.push(std::move(row));
    }
    Json out = Json::object();
    out.set("columns", "[type, friendly, category, role, ins, outs, exits, proof, unsupported?]");
    out.set("rows", std::move(rows));
    out.set("total", static_cast<u64>(found.size()));
    if (end < found.size()) out.set("next_cursor", static_cast<u64>(end));
    return out.dump();
}

Result<std::string> read_node_type(const script::NodeCatalog& cat, const Json& args) {
    const NodeTypeInfo* e = cat.find(args["type"].as_string());
    if (e == nullptr) return refused("E_NOT_IN_CATALOG", "No node type \"" + args["type"].as_string() + "\"; search with {op:\"catalog\",query}");
    const std::shared_ptr<const script::NodeDocs> docs = ui::script_node_docs();
    const script::NodeDoc*                        doc  = docs ? docs->find(e->name) : nullptr;
    Json ports = Json::array();
    for (const script::CatalogPort& p : e->ports) {
        Json port = Json::object();
        port.set("name", p.name);
        port.set("type", std::string(script::pin_type_name(p.type)));
        port.set("dir", p.output ? "out" : "in");
        if (const script::ServerInput* server = script::server_input(e->name, p.name)) port.set("doc", script::server_input_note(*server));
        else if (const script::PinDoc* pin = doc ? doc->pin(p.name) : nullptr) port.set("doc", pin->text);
        ports.push(std::move(port));
    }
    Json exits = Json::array();
    for (const script::CatalogExit& x : e->exits) {
        Json exit = Json::array();
        exit.push(static_cast<u64>(x.ordinal));
        exit.push(id_json(HexKey(x.name_hash, foundation::k0xHex16)));
        exits.push(std::move(exit));
    }
    Json out = Json::object();
    out.set("type", e->name);
    out.set("friendly", e->friendly);
    out.set("category", e->category);
    out.set("role", role_name(e->role));
    out.set("expression", e->is_expression);
    out.set("entry", e->is_flow);
    out.set("game_class", e->bind_class);
    out.set("ports", std::move(ports));
    out.set("exits", std::move(exits));
    out.set("offered", offered(*e, false));
    const script::ProofLedger& ledger = agent_proof_ledger();
    out.set("proof", proof_of(*e, ledger));
    Json forms = Json::array();
    for (const std::string& form : script::proven_forms(*e, ledger)) forms.push(form);
    out.set("proven_forms", std::move(forms));
    if (doc != nullptr) {
        Json d = Json::object();
        d.set("category", doc->category);
        if (doc->written()) d.set("summary", doc->summary);
        if (!doc->use.empty()) d.set("use", doc->use);
        if (!doc->exit_note.empty()) d.set("exits", doc->exit_note);
        Json examples = Json::array();
        for (const u64 asset : doc->examples) examples.push(id_json(HexKey(asset, foundation::k0xHex16)));
        if (!doc->examples.empty()) d.set("examples", std::move(examples));
        out.set("doc", std::move(d));
    }
    if (!e->unsupported.empty()) out.set("unsupported", e->unsupported);
    return out.dump();
}

Json literal_json(const model::Document& doc, const script::Literal& l) {
    using script::PinType;
    switch (l.type) {
    case PinType::Int: return Json(static_cast<std::int64_t>(l.bits));
    case PinType::Real: {
        const u32 bits = static_cast<u32>(l.bits);
        float     f{};
        std::memcpy(&f, &bits, sizeof f);
        return Json(static_cast<double>(f));
    }
    case PinType::Bool: return Json(l.bits != 0);
    case PinType::Text:
    case PinType::FixedText: return Json(l.text);
    case PinType::Actor: {
        if (l.game_none) return Json("none");
        const model::Actor* a = script::referenced_actor(doc, l);
        return Json(a ? handle_of(*a) : std::string("missing"));
    }
    default: return id_json(HexKey(l.bits, foundation::k0xHex16));
    }
}

Json attached_json(const ui::EditorController& c, const script::GraphStore& store, std::string_view graph) {
    Json list = Json::array();
    for (const script::Attached& a : script::attached_scripts(c.document(), store, script_map_name(c))) {
        if (!a.graph || *a.graph != graph) continue;
        const model::Actor* actor = model::find_actor(c.document(), a.actor);
        if (actor) list.push(handle_of(*actor));
    }
    return list;
}

Json verdict_row(const ScriptVerdict& v) {
    Json row = Json::array();
    row.push(id_json(HexKey(v.asset, foundation::k0xHex16)));
    row.push(v.role);
    row.push(v.category);
    row.push(v.on);
    row.push(v.verdict);
    row.push(v.editable);
    row.push(v.why);
    row.push(v.host_copy.empty() ? Json() : Json(v.host_copy));
    return row;
}

Result<std::string> read_list_graphs(const ui::EditorController& c) {
    Json graphs = Json::array();
    if (const auto& store = c.session().graphs()) {
        for (const std::string& name : store->names()) {
            const std::shared_ptr<const AuthoredGraph> g = store->get(name);
            Json row = Json::object();
            row.set("graph", name);
            row.set("nodes", static_cast<u64>(g ? g->nodes.size() : 0));
            row.set("attached", attached_json(c, *store, name));
            row.set("editable", true);
            graphs.push(std::move(row));
        }
    }
    Json scripts = Json::array();
    for (const ScriptVerdict& v : script_verdicts(c)) scripts.push(verdict_row(v));
    Json out = Json::object();
    out.set("graphs", std::move(graphs));
    out.set("stock_columns", "[asset, role, category, on, verdict, editable, why_not, host_copy]");
    out.set("stock", std::move(scripts));
    out.set("rule", "Authored graphs are editable. A stock script is editable only after graph.open_stock, which needs verdict "
                    "equivalent (its lift recompiles to the game's own script).");
    return out.dump();
}

struct ResolvedGraph {
    std::shared_ptr<const AuthoredGraph> graph;
    bool                                 editable{};
    std::optional<ScriptVerdict>         verdict;
};

Result<ResolvedGraph> resolve_graph(const ui::EditorController& c, const std::string& name) {
    if (const auto& store = c.session().graphs()) {
        if (auto g = store->get(name)) return ResolvedGraph{std::move(g), true, std::nullopt};
    }
    const std::optional<u64> asset = script_asset_of(name);
    if (!asset) return Result<ResolvedGraph>(std::vector<Diagnostic>{agent_error("E_GRAPH_UNKNOWN", "No graph \"" + name + "\"; list them with {op:\"list_graphs\"}")});
    for (const ScriptVerdict& v : script_verdicts(c)) {
        if (v.asset != *asset) continue;
        if (!v.lift || v.lift->graph.empty()) {
            return Result<ResolvedGraph>(std::vector<Diagnostic>{agent_error("E_SCRIPT_NO_GRAPH", "Script " + foundation::id_name(*asset, IdKind::Script) + " (" + v.verdict + ") has no graph to read: " + v.why)});
        }
        Result<AuthoredGraph> parsed = script::parse_graph(v.lift->graph);
        if (!parsed.ok()) return Result<ResolvedGraph>(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
        return ResolvedGraph{std::make_shared<const AuthoredGraph>(std::move(parsed.value())), false, v};
    }
    return Result<ResolvedGraph>(std::vector<Diagnostic>{agent_error("E_GRAPH_UNKNOWN", "This level runs no stock script " + foundation::id_name(*asset, IdKind::Script))});
}

Json refusals_json(const std::vector<script::GraphRefusal>& list) {
    Json out = Json::array();
    for (const script::GraphRefusal& r : list) {
        Json row = Json::array();
        row.push(static_cast<u64>(r.node));
        row.push(r.code);
        row.push(r.message);
        out.push(std::move(row));
    }
    return out;
}

Json proof_unavailable(std::string why) {
    Json out = Json::object();
    out.set("tier", "unavailable");
    out.set("why", std::move(why));
    return out;
}

// S3 6.2: per node, proven or unchecked under the proof the editor's Play and Export surfaces use. Node 0 is the
// script as a whole.
Json proof_json(const AuthoredGraph& g, std::string_view name, const script::GeneratedModule& module) {
    ScriptStageInput in;
    in.proof = ui::editor_script_proof();
    Json                    unchecked = Json::array();
    std::unordered_set<u32> gapped;
    for (const UncheckedPart& part : graph_unchecked_parts(in, std::string(name), g, module)) {
        if (g_mutant_verdict_hides_unchecked) break;
        gapped.insert(part.node);
        Json keys = Json::array();
        for (const std::string& k : part.keys) keys.push(k);
        Json row = Json::array();
        row.push(static_cast<u64>(part.node));
        row.push(part.type);
        row.push(part.why);
        row.push(std::move(keys));
        unchecked.push(std::move(row));
    }
    Json proven = Json::array();
    for (const script::GraphNode& n : g.nodes) {
        if (!gapped.contains(n.id)) proven.push(static_cast<u64>(n.id));
    }
    Json out = Json::object();
    out.set("tier", unchecked.size() == 0 ? "proven" : "unchecked");
    out.set("columns", "[node, type, why, keys]");
    out.set("unchecked", std::move(unchecked));
    out.set("proven", std::move(proven));
    return out;
}

Json compile_json(const ui::EditorController& c, const script::NodeCatalog& cat, const AuthoredGraph& g, std::string_view name, bool generate) {
    const std::vector<script::GraphRefusal> refusals = script::unsupported_constructs(g, cat, c.document());
    Json out = Json::object();
    out.set("refusals", refusals_json(refusals));
    out.set("warnings", refusals_json(script::graph_warnings(g, script_node_catalog())));
    bool ok = refusals.empty();
    if (ok) {
        const auto lowered = script::lower(g, cat, c.document(), name);
        ok = lowered.ok();
        if (!ok) out.set("lower_error", lowered.diagnostics().empty() ? std::string("lower failed") : lowered.diagnostics().front().message);
    }
    if (ok) {
        const auto generated = script::generate(g, cat, c.document(), name, &c.session().project_events());
        if (generated.ok()) {
            out.set("proof", proof_json(g, name, generated.value()));
        } else {
            const std::string why = generated.diagnostics().empty() ? std::string("generate failed") : generated.diagnostics().front().message;
            out.set("proof", proof_unavailable("the graph does not generate: " + why));
            if (generate) {
                ok = false;
                out.set("generate_error", why);
            }
        }
    } else {
        out.set("proof", proof_unavailable("the graph does not compile; fix its refusals first"));
    }
    out.set("ok", ok);
    out.set("level", generate ? "generate" : "check");
    return out;
}

// GOALFLASH-V3 §4.6: a light port reads as its light, {"name","h"} or {"name":"deleted light"}; a level port as "this level".
Json port_literal_json(const model::Document& doc, std::string_view node_class, std::string_view port, const script::Literal& l) {
    const auto role = script::port_role(node_class, port);
    if (!role || l.type != script::PinType::Symbol) return literal_json(doc, l);
    if (*role == script::PortRole::ThisLevel) return Json(*ui::role_literal_label(doc, node_class, port, l));
    const ui::LightRef ref = ui::light_ref(doc, l.bits);
    Json out = Json::object();
    out.set("name", ref.name);
    if (ref.handle) out.set("h", *ref.handle);
    return out;
}

Json node_json(const ui::EditorController& c, const script::NodeCatalog& cat, const AuthoredGraph& g, const script::GraphNode& n, bool full) {
    Json lits = Json::object();
    for (const auto& [port, lit] : n.literals) lits.set(port, port_literal_json(c.document(), n.type, port, lit));
    if (!n.variable.empty()) lits.set("@var", n.variable);
    if (!full) {
        Json row = Json::array();
        row.push(static_cast<u64>(n.id));
        row.push(n.type);
        if (lits.size() != 0) row.push(std::move(lits));
        return row;
    }
    Json node = Json::object();
    node.set("id", static_cast<u64>(n.id));
    node.set("type", n.type);
    if (const NodeTypeInfo* e = cat.find(n.type)) node.set("friendly", e->friendly);
    Json at = Json::array();
    at.push(static_cast<double>(n.x));
    at.push(static_cast<double>(n.y));
    node.set("at", std::move(at));
    if (lits.size() != 0) node.set("lit", std::move(lits));
    Json ports = Json::array();
    for (const script::CatalogPort& p : script::node_ports(g, cat, n.id)) {
        ports.push(std::string(p.output ? "out " : "in ") + p.name + ":" + std::string(script::pin_type_name(p.type)));
    }
    node.set("ports", std::move(ports));
    if (n.raw) node.set("raw", true);
    if (n.clip) node.set("clip", clip_json(*n.clip));
    Json plays = Json::array();
    for (const script::PlayLink& p : g.plays) {
        if (p.from != n.id) continue;
        Json play = Json::object();
        play.set("to", static_cast<u64>(p.to));
        play.set("skip_on_fast_forward", p.skip_on_fast_forward);
        plays.push(std::move(play));
    }
    if (plays.size() != 0) node.set("plays", std::move(plays));
    if (const NodeTypeInfo* e = cat.find(n.type);
        e && (e->role == script::NodeRole::SetVariable || (e->role == script::NodeRole::Bind && !e->exits.empty())) && script::waits_for_delayinit(g, cat, n.id)) {
        node.set("wait_for_delayed_init", true);
    }
    return node;
}

Result<std::string> read_get_graph(const ui::EditorController& c, const script::NodeCatalog& cat, const Json& args) {
    const std::string& name = args["graph"].as_string();
    Result<ResolvedGraph> resolved = resolve_graph(c, name);
    if (!resolved.ok()) return Result<std::string>(std::vector<Diagnostic>(resolved.diagnostics().begin(), resolved.diagnostics().end()));
    const AuthoredGraph& g    = *resolved.value().graph;
    const bool           full = args["detail"].as_string() == "full";
    const std::size_t    budget_bytes = 4 * static_cast<std::size_t>(std::max(200.0, args["max_tokens"].as_number(4000)));
    const std::size_t    start = std::min(g.nodes.size(), static_cast<std::size_t>(args["cursor"].as_number(0)));

    Json out = Json::object();
    out.set("graph", name);
    out.set("editable", resolved.value().editable);
    if (const auto& v = resolved.value().verdict) out.set("verdict", verdict_row(*v));
    if (resolved.value().editable && c.session().graphs()) out.set("attached", attached_json(c, *c.session().graphs(), name));
    if (start == 0) {
        Json vars = Json::array();
        for (const script::GraphVariable& v : g.variables) {
            Json row = Json::array();
            row.push(v.name);
            row.push(std::string(script::var_kind_name(v.kind)));
            vars.push(std::move(row));
        }
        out.set("variables", std::move(vars));
        if (args["check"].as_bool(true)) out.set("compile", compile_json(c, cat, g, name, false));
    }

    Json                    nodes = Json::array();
    std::unordered_set<u32> page;
    std::size_t             used = 0, i = start;
    for (; i < g.nodes.size(); ++i) {
        Json row = node_json(c, cat, g, g.nodes[i], full);
        const std::size_t bytes = row.dump().size() + 1;
        if (used + bytes > budget_bytes && !page.empty()) break;
        used += bytes;
        page.insert(g.nodes[i].id);
        nodes.push(std::move(row));
    }
    Json exec = Json::array();
    for (const script::ExecLink& l : g.links) {
        if (!page.contains(l.from)) continue;
        Json row = Json::array();
        row.push(static_cast<u64>(l.from));
        row.push(static_cast<u64>(l.exit));
        row.push(static_cast<u64>(l.to));
        exec.push(std::move(row));
    }
    Json data = Json::array();
    for (const script::DataLink& l : g.data) {
        if (!page.contains(l.to)) continue;
        Json row = Json::array();
        row.push(static_cast<u64>(l.from));
        row.push(l.out_port);
        row.push(static_cast<u64>(l.to));
        row.push(l.in_port);
        data.push(std::move(row));
    }
    Json reads = Json::array();
    for (const script::VariableRead& r : g.reads) {
        if (!page.contains(r.node)) continue;
        Json row = Json::array();
        row.push(r.variable);
        row.push(static_cast<u64>(r.node));
        row.push(r.component.empty() ? r.port : r.port + "." + r.component);
        reads.push(std::move(row));
    }
    out.set("nodes", std::move(nodes));
    out.set("exec", std::move(exec));
    out.set("data", std::move(data));
    out.set("reads", std::move(reads));
    out.set("total_nodes", static_cast<u64>(g.nodes.size()));
    if (i < g.nodes.size()) out.set("next_cursor", static_cast<u64>(i));
    return out.dump();
}

// The level's events by name or hash, with what raises each and how many scripts listen (MCP_DESIGN 10.6).
Result<std::string> read_events(const ui::EditorController& c, const Json& args) {
    const auto lower = [](std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    constexpr std::size_t kSourcesShown = 4;
    const std::string     query         = lower(args["query"].as_string());
    const auto            limit         = static_cast<std::size_t>(args["limit"].as_number(50));
    Json                  rows          = Json::array();
    std::size_t           matched       = 0;
    for (const script::EventRef& e : level_events(c).all()) {
        const HexKey hash(e.hash, foundation::k0xHex16);
        if (!query.empty() && lower(e.name).find(query) == std::string::npos && !hash.spelled_contains(query)) continue;
        if (++matched > limit) continue;
        Json row = Json::object();
        set_id(row, "event", hash, IdKind::Event);
        row.set("name", e.name.empty() ? Json() : Json(e.name));
        Json raised = Json::array();
        for (std::size_t i = 0; i < e.sources.size() && i < kSourcesShown; ++i) {
            const script::EventSource& s = e.sources[i];
            raised.push(std::string(script::event_kind_label(s.kind)) + (s.label.empty() ? "" : ": " + s.label));
        }
        row.set("raised_by", std::move(raised));
        row.set("sources", static_cast<u64>(e.sources.size()));
        row.set("listeners", static_cast<u64>(e.listeners.size()));
        rows.push(std::move(row));
    }
    Json out = Json::object();
    out.set("events", std::move(rows));
    out.set("matched", static_cast<u64>(matched));
    return out.dump();
}

// The spec form's sidecar: each spec key and the node it owns, to pass back as `ids` in the next spec call.
Json spec_ids(const OpContext& ctx, const Json& entry, std::size_t index) {
    Json ids = Json::object();
    const Json& nodes = entry["spec"]["nodes"];
    for (const std::string& key : nodes.keys()) {
        if (const Json& given = entry["ids"][key]; given.is_number()) {
            ids.set(key, given);
            continue;
        }
        const auto bound = ctx.handles.bound.find(spec_binding(index, key));
        if (bound == ctx.handles.bound.end() || bound->second.added.empty()) continue;
        const std::optional<std::string> handle = object_handle(bound->second.added.front());
        if (!handle) continue;
        u32 id = 0;
        std::from_chars(handle->data() + handle->rfind('/') + 1, handle->data() + handle->size(), id);
        ids.set(key, static_cast<u64>(id));
    }
    Json row = Json::object();
    row.set("graph", entry["graph"]);
    row.set("ids", std::move(ids));
    return row;
}

// One event's senders and listeners, as the Events panel shows them, with the objects as handles.
Result<std::string> read_event(const ui::EditorController& c, const Json& args) {
    constexpr std::size_t kShown = 20;
    const std::string&    want   = args["event"].as_string();
    const script::EventRegistry& events = level_events(c);
    const script::EventRef*      e      = nullptr;
    for (const script::EventRef& r : events.all()) {
        if (r.name == want || HexKey(r.hash, foundation::k0xHex16).spells(want) || (r.name.ends_with("/" + want) && !want.empty())) e = &r;
    }
    if (e == nullptr) return refused("E_EVENT_UNKNOWN", "No event \"" + want + "\"; {\"k\":\"script\",\"op\":\"events\",\"query\":...} searches them");
    const auto actor_handle = [&c](ActorId id) -> Json {
        const model::Actor* a = id == ActorId{} ? nullptr : model::find_actor(c.document(), id);
        return a ? Json(handle_of(*a)) : Json();
    };
    Json senders = Json::array();
    for (std::size_t i = 0; i < e->sources.size() && i < kShown; ++i) {
        const script::EventSource& s = e->sources[i];
        Json row = Json::object();
        row.set("kind", std::string(script::event_kind_label(s.kind)));
        if (!s.label.empty()) row.set("label", s.label);
        if (Json id = actor_handle(s.actor); !id.is_null()) row.set("id", std::move(id));
        if (s.asset != 0) set_id(row, "script", HexKey(s.asset, foundation::k0xHex16), IdKind::Script);
        senders.push(std::move(row));
    }
    Json listeners = Json::array();
    for (std::size_t i = 0; i < e->listeners.size() && i < kShown; ++i) {
        const script::EventListener& l = e->listeners[i];
        Json row = Json::object();
        set_id(row, "script", HexKey(l.asset, foundation::k0xHex16), IdKind::Script);
        if (Json id = actor_handle(l.host); !id.is_null()) row.set("host", std::move(id));
        listeners.push(std::move(row));
    }
    Json out = Json::object();
    set_id(out, "event", HexKey(e->hash, foundation::k0xHex16), IdKind::Event);
    out.set("name", e->name);
    out.set("senders", std::move(senders));
    out.set("listeners", std::move(listeners));
    if (e->sources.size() > kShown) out.set("senders_total", static_cast<u64>(e->sources.size()));
    if (e->listeners.size() > kShown) out.set("listeners_total", static_cast<u64>(e->listeners.size()));
    if (!script::event_has_sender(*e)) out.set("warning", "W_NO_SENDER: nothing on this level or in the stock scripts sends it");
    return out.dump();
}

Json graph_verdicts(const OpContext& ctx, const Json& graphs) {
    Json out = Json::array();
    if (g_mutant_no_graph_verdicts) return out;
    const script::NodeCatalog*                 cat   = script_node_catalog();
    const std::shared_ptr<script::GraphStore>& store = ctx.shell.session().graphs();
    for (std::size_t index = 0; index < graphs.size(); ++index) {
        const Json&       entry  = graphs[index];
        const std::string verify = entry["verify"].is_string() ? entry["verify"].as_string() : "check";
        const bool        spec   = entry["spec"].is_object();
        if (verify == "none") {
            if (spec) out.push(spec_ids(ctx, entry, index));
            continue;
        }
        const std::string&                         name  = entry["graph"].as_string();
        const std::shared_ptr<const AuthoredGraph> graph = store ? store->get(name) : nullptr;
        Json row = spec ? spec_ids(ctx, entry, index) : Json::object();
        row.set("graph", name);
        if (graph && cat) {
            row.set("compile", compile_json(ctx.shell, *cat, *graph, name, verify == "generate"));
        } else {
            Json missing = Json::object();
            missing.set("ok", false);
            missing.set("error", cat ? "the graph is gone" : "the script node catalogue files were not found");
            row.set("compile", std::move(missing));
        }
        out.push(std::move(row));
    }
    return out;
}

// S3 P8: the gamemode patterns graph.add_pattern inserts, offered or not on this level's mode, each with its
// parameters and its proof status under the editor's ledger.
Result<std::string> read_patterns(const ui::EditorController& c, const script::NodeCatalog& cat, const Json& args) {
    const ContentServices&        content = content_services();
    const script::StarterLibrary* lib     = content.starters ? content.starters() : nullptr;
    if (lib == nullptr) return refused("E_UNAVAILABLE", "The gamemode patterns are not loaded in this editor");
    const auto lower_ascii = [](std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    const std::string query = lower_ascii(args["query"].as_string());
    const std::string family(c.play_preset().key);
    Json rows = Json::array();
    for (const script::StarterOffer& offer : ui::evidence::gated_offers(true, script::patterns_for(*lib, family))) {
        const script::Starter& p = *offer.starter;
        if (!query.empty() && lower_ascii(p.key + " " + p.title + " " + p.sentence).find(query) == std::string::npos) continue;
        Json row = Json::object();
        row.set("pattern", p.key);
        row.set("title", p.title);
        row.set("available", offer.available);
        row.set("sentence", offer.sentence);
        Json params = Json::array();
        for (const script::StarterParam& param : p.params) {
            Json q = Json::object();
            q.set("name", param.name);
            q.set("type", param.trigger                             ? std::string("trigger")
                          : !param.choices.empty()                  ? std::string("choice")
                          : param.player                            ? std::string("player")
                          : param.item                              ? std::string("item")
                          : param.team                              ? std::string("team")
                          : param.screen                            ? std::string("screen")
                          : param.type == script::PinType::Symbol    ? std::string("event")
                          : param.type == script::PinType::FixedText ? std::string("text")
                                                                    : std::string(script::pin_type_name(param.type)));
            q.set("required", !param.fallback.has_value());
            if (param.minimum) q.set("min", *param.minimum);
            if (!param.choices.empty()) {
                Json choices = Json::array();
                for (const script::StarterChoice& option : param.choices) choices.push(option.label);
                q.set("choices", std::move(choices));
            }
            params.push(std::move(q));
        }
        row.set("params", std::move(params));
        const script::PatternStatus st = script::pattern_status(p, cat, agent_proof_ledger());
        row.set("proof", std::string(script::proof_name(st.tier)));
        if (st.tier != script::Proof::Proven) row.set("unchecked", st.sentence);
        rows.push(std::move(row));
    }
    Json out = Json::object();
    out.set("mode", family);
    out.set("patterns", std::move(rows));
    return out.dump();
}

// A symbol input's choices by the names the graph panel's Pick list shows, with the value each writes (what
// graph.set_literal takes, as is or by its name) and where the level uses it.
Result<std::string> read_symbols(const ui::EditorController& c, const Json& args) {
    const std::string& kind_name = args["kind"].as_string();
    ui::SymbolKind     kind      = ui::SymbolKind::Event;
    if (kind_name == "sound") kind = ui::SymbolKind::Sound;
    else if (kind_name == "symbol") kind = ui::SymbolKind::Other;
    else if (!kind_name.empty() && kind_name != "event") return refused("E_ARGS", "script symbols: kind is event, sound or symbol");
    const ui::SymbolChoiceIndex& index = level_symbols(c);
    std::vector<u32>             rows;
    index.search(kind, args["query"].as_string(), rows);
    const auto limit = static_cast<std::size_t>(args["limit"].as_number(50));
    Json       list  = Json::array();
    for (std::size_t i = 0; i < rows.size() && i < limit; ++i) {
        const ui::SymbolChoice& choice = index.choices(kind)[rows[i]];
        Json row = Json::object();
        row.set("name", choice.label);
        set_id(row, "symbol", HexKey(choice.value, foundation::k0xHex16), IdKind::Field);
        const std::string used = index.where_used(kind, choice);
        if (!used.empty()) row.set("used", used);
        list.push(std::move(row));
    }
    Json out = Json::object();
    out.set("kind", std::string(ui::symbol_kind_noun(kind)));
    out.set("symbols", std::move(list));
    out.set("matched", static_cast<u64>(rows.size()));
    return out.dump();
}

Result<std::string> read_script(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr) return refused("E_INTERNAL", "script reads run on the main thread");
    const ui::EditorController& c  = *rc.shell;
    const std::string&          op = args["op"].as_string();
    if (op == "list_graphs") return read_list_graphs(c);
    if (op == "events") return read_events(c, args);
    if (op == "event") return read_event(c, args);
    if (op == "symbols") return read_symbols(c, args);
    const script::NodeCatalog* cat = script_node_catalog();
    if (cat == nullptr) return refused("E_UNAVAILABLE", "The script node catalogue files were not found (script/ beside the editor)");
    if (op == "catalog") return read_catalog(*cat, args);
    if (op == "node_type") return read_node_type(*cat, args);
    if (op == "patterns") return read_patterns(c, *cat, args);
    if (op == "get_graph") return read_get_graph(c, *cat, args);
    if (op == "check") {
        const std::string& name = args["graph"].as_string();
        Result<ResolvedGraph> resolved = resolve_graph(c, name);
        if (!resolved.ok()) return Result<std::string>(std::vector<Diagnostic>(resolved.diagnostics().begin(), resolved.diagnostics().end()));
        return compile_json(c, *cat, *resolved.value().graph, name, args["verify"].as_string() == "generate").dump();
    }
    return refused("E_ARGS", "script ops: catalog, node_type, list_graphs, get_graph, check, events, event, symbols, patterns");
}

const bool registered = [] {
    ReadKindDef script;
    script.kind        = "script";
    script.signature   = "script {op:catalog|node_type|list_graphs|get_graph|check|events|event|symbols|patterns, query?, event?, kind?:event|sound|symbol, type?, graph?, detail?:concise|full, "
                         "cursor?, limit?, max_tokens?, verify?:check|generate}";
    script.summary     = "Script graphs: the node palette with pin types, a graph's nodes/pins/edges/variables (paged by tokens), "
                         "per-script verdicts and why a script is not editable, compile feedback with each node proven or unchecked, "
                         "the level's events by name or hash, a symbol input's choices by name, and the gamemode patterns graph.add_pattern inserts.";
    script.examples    = {R"({"k":"script","op":"catalog","query":"loop"})", R"({"k":"script","op":"get_graph","graph":"end_at_n"})",
                          R"({"k":"script","op":"list_graphs"})", R"({"k":"script","op":"patterns","query":"round"})"};
    script.main_thread = true;
    script.cost_ms     = 1.0;
    script.run         = read_script;
    register_read_kind(std::move(script));
    register_graphs_verdicts(graph_verdicts);
    return true;
}();

}  // namespace

namespace {

// The nodes whose own record, incoming wires, variable reads or exec links differ between the two graphs.
std::unordered_set<u32> touched_nodes(const AuthoredGraph* before, const AuthoredGraph& after) {
    std::unordered_set<u32> touched;
    if (before == nullptr) {
        for (const script::GraphNode& n : after.nodes) touched.insert(n.id);
        return touched;
    }
    for (const script::GraphNode& n : after.nodes) {
        const script::GraphNode* was = before->node(n.id);
        if (was == nullptr || !(*was == n)) touched.insert(n.id);
    }
    const auto keyed = [](const AuthoredGraph& g) {
        std::unordered_map<std::string, std::pair<u32, u32>> keys;
        for (const script::ExecLink& l : g.links) keys.try_emplace("x|" + std::to_string(l.from) + "|" + std::to_string(l.exit) + "|" + std::to_string(l.to), l.from, l.to);
        for (const script::DataLink& l : g.data) keys.try_emplace("d|" + std::to_string(l.from) + "|" + l.out_port + "|" + std::to_string(l.to) + "|" + l.in_port, l.from, l.to);
        for (const script::VariableRead& r : g.reads) keys.try_emplace("r|" + r.variable + "|" + std::to_string(r.node) + "|" + r.port + "|" + r.component, r.node, r.node);
        return keys;
    };
    const auto was = keyed(*before), now = keyed(after);
    const auto mark_missing = [&](const auto& from, const auto& in) {
        for (const auto& [key, ends] : from) {
            if (in.contains(key)) continue;
            touched.insert(ends.first);
            touched.insert(ends.second);
        }
    };
    mark_missing(was, now);
    mark_missing(now, was);
    return touched;
}

}  // namespace

Json summarize_proof(const Json& proof, const AuthoredGraph* before, const AuthoredGraph& after) {
    if (!proof.find("unchecked")) return proof;   // tier "unavailable" carries only its reason
    const std::unordered_set<u32> touched = touched_nodes(before, after);
    const auto listed = [&](u32 node) { return node == 0 || touched.contains(node); };
    Json unchecked = Json::array(), proven = Json::array();
    for (const Json& row : proof["unchecked"].items()) {
        if (listed(static_cast<u32>(row[std::size_t{0}].as_number()))) unchecked.push(row);
    }
    for (const Json& node : proof["proven"].items()) {
        if (listed(static_cast<u32>(node.as_number()))) proven.push(node);
    }
    Json counts = Json::object();
    counts.set("unchecked", static_cast<u64>(proof["unchecked"].size()));
    counts.set("proven", static_cast<u64>(proof["proven"].size()));
    Json out = Json::object();
    out.set("tier", proof["tier"]);
    out.set("counts", std::move(counts));
    out.set("listed", "nodes this edit added or changed; proof:\"full\" lists every node");
    out.set("columns", proof["columns"]);
    out.set("unchecked", std::move(unchecked));
    out.set("proven", std::move(proven));
    return out;
}

}  // namespace echo::agent
