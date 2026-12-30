#include <echo/scripting/stock_lift.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_import.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/timeline_clips.hpp>

#include "codegen_internal.hpp"
#include "flow_kinds/recognizer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::script {
namespace {

// The nodes whose outputs an operator DAG reads (`;port node_<hex> <port>`).
void add_port_reads(std::string_view dag, std::set<std::string>& read) {
    for (std::size_t at = dag.find(";port "); at != std::string_view::npos; at = dag.find(";port ", at + 1)) {
        const std::size_t from = at + 6, end = dag.find(' ', from);
        if (end != std::string_view::npos) read.emplace(dag.substr(from, end - from));
    }
}


namespace fs = std::filesystem;

constexpr int kStockLiftFormat = 6;   // 2: graphs carrying Raw parts are refused; 3: operator chains lifted; 4: lane offsets;
                                      // 5: the editor keeps a Raw-carrying graph for verification; 6: accessor arguments
constexpr std::string_view kCacheMagic = "echo-stock-lift";

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0;;) {
        const std::size_t next = s.find(sep, at);
        out.push_back(s.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (next == std::string_view::npos) return out;
        at = next + 1;
    }
}

std::optional<u64> decimal(std::string_view s) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

// A source in data_edges.hpp's text form (script_data_edges_rows.py joins the committed JSON array
// with ':', a null as '-'), read as ingest reads the array: the same tags and arities, the same refusals.
bool read_place(std::string_view text, Place& out, std::string& why) {
    out = Place{};
    const auto refuse = [&](std::string_view what) {
        why = "data lift: source `" + std::string(text) + "` " + std::string(what);
        return false;
    };
    if (text.starts_with("derived:")) {
        const std::string_view list = text.substr(8);
        if (list.size() < 2 || list.front() != '{' || list.back() != '}') return refuse("is not a contributor list");
        out.kind = PlaceKind::Derived;
        const std::string_view inner = list.substr(1, list.size() - 2);
        if (inner.empty()) return true;
        for (std::string_view c : split(inner, ',')) {
            if (c.starts_with("derived")) return refuse("nests a derived value");
            Place p;
            if (!read_place(c, p, why)) return false;
            out.contributors.push_back(std::move(p));
        }
        return true;
    }
    const std::vector<std::string_view> f = split(text, ':');
    const std::string_view tag = f[0];
    const std::optional<PlaceKind> kind = place_kind_from_tag(tag);
    if (!kind) return refuse("has a tag the ingest does not model");
    out.kind = *kind;
    const std::size_t n = f.size();
    switch (*kind) {
        case PlaceKind::Const: {
            const std::optional<u64> bits = n == 3 || n == 4 ? decimal(f[1]) : std::nullopt;
            const std::optional<u64> width = n == 3 || n == 4 ? decimal(f[2]) : std::nullopt;
            const std::optional<u64> at = n == 4 ? decimal(f[3]) : std::optional<u64>(0);
            if (!bits || !width || !at || *width > 0xffffffffull || *at > 0xffffffffull) break;
            out.bits = *bits;
            out.width = static_cast<u32>(*width);
            out.at = static_cast<u32>(*at);
            return true;
        }
        case PlaceKind::RData: {
            const std::optional<u64> addr = n >= 2 && n <= 4 ? decimal(f[1]) : std::nullopt;
            const std::optional<u64> width = n >= 3 ? decimal(f[2]) : std::optional<u64>(0);
            const std::optional<u64> at = n == 4 ? decimal(f[3]) : std::optional<u64>(0);
            if (!addr || !width || !at || *width > 0xffffffffull || *at > 0xffffffffull) break;
            out.bits = *addr;
            out.width = static_cast<u32>(*width);
            out.at = static_cast<u32>(*at);
            return true;
        }
        case PlaceKind::Param: {
            const std::optional<u64> offset = n == 3 ? decimal(f[1]) : std::nullopt;
            const std::optional<u64> width = n == 3 ? decimal(f[2]) : std::nullopt;
            if (!offset || !width) break;
            out.bits = *offset;
            out.width = static_cast<u32>(*width);
            return true;
        }
        case PlaceKind::Referent:
            if (n != 2 && n != 3) break;
            out.referent.name.assign(f[1]);
            return true;
        case PlaceKind::Expression:
            if (n != 2) break;
            out.name.assign(f[1]);
            return true;
        case PlaceKind::Port: {
            if (n != 4 || f[3] == "-") break;
            const std::optional<ParsedLocalName> local = parse_local_name(f[1]);
            if (!local || local->is_lambda_capture) return refuse("does not name a node instance");
            out.port = PortRef{local->node, std::string(f[3])};
            out.name.assign(f[2]);
            return true;
        }
        case PlaceKind::Derived: break;
        case PlaceKind::Unknown:
        case PlaceKind::Conflict:
            if (n != 1) break;
            return true;
    }
    return refuse("has a shape the ingest does not model");
}

using PortKey = std::pair<std::string, std::string>;

unsigned member_size(int code) {
    switch (code) {
        case 0: case 1: return 4;
        case 2: case 3: case 5: return 8;
        case 4: return 1;
        case 6: return 64;
        case 7: return 24;
        default: return 0;
    }
}

const PortSpec* port_of(const SchemaTable& schema, const ScriptGraph& g, const PortRef& dst) {
    for (const NodeInstance& n : g.nodes) {
        if (n.id.raw != dst.node.raw) continue;
        const auto s = schema.find(n.type_class);
        if (s == schema.end()) return nullptr;
        for (const PortSpec& p : s->second.ports) {
            if (p.name == dst.port || port_member(p.name) == dst.port) return &p;
        }
    }
    return nullptr;
}

// The literal pool: the bytes at each .rdata RVA the lift names, as wide as the port (text up to its
// terminator; an actor, its 8-byte node id), read from the image as the harness reads its mapped copy (a tail past the section's
// raw data maps as zeros).
void fill_pool(ScriptGraph& g, const SchemaTable& schema, const ScriptModule& m) {
    std::set<u64> texts;
    const auto take = [&](u64 rva, unsigned size, bool text) {
        if (rva > 0xffffffffull) return;
        const std::optional<std::span<const u8>> at = m.bytes_at_rva(static_cast<u32>(rva));
        if (!at) return;
        std::vector<u8> bytes;
        if (text) {
            for (std::size_t i = 0; i < at->size() && i < 256 && (*at)[i] != 0; ++i) bytes.push_back((*at)[i]);
        } else {
            bytes.assign(at->begin(), at->begin() + (std::min<std::size_t>)(size, at->size()));
            bytes.resize(size, 0);
        }
        const auto [cell, fresh] = g.literal_pool.try_emplace(rva, bytes);
        if (text) texts.insert(rva);
        // a number and a vector may start at one address: the cell holds the wider of the two
        else if (!fresh && cell->second.size() < size && !texts.contains(rva) && !lift_kind_off("pool_widest_value")) cell->second = std::move(bytes);
    };
    const bool actor_nodeid = !lift_kind_off("codegen_actor_table_nodeid");
    for (const LiteralBinding& lit : g.literal_bindings) {
        if (!lit.value.is_rdata) continue;
        if (const PortSpec* p = port_of(schema, g, lit.dst)) {
            take(lit.value.bits, p->type_code == 7 && actor_nodeid ? 8 : member_size(p->type_code), p->type_code == 5 || p->type_code == 6);
            continue;
        }
        for (const NodeInstance& n : g.nodes) {
            const auto s = n.id.raw == lit.dst.node.raw ? schema.find(n.type_class) : schema.end();
            if (s == schema.end()) continue;
            for (const auto& in : s->second.input_members) {
                if (in.member == lit.dst.port)
                    take(lit.value.bits, in.valtype == 7 && actor_nodeid ? 8 : in.size, in.valtype == 5 || in.valtype == 6);
                else if (in.valtype == 1 && in.size > 4 && lit.dst.port.size() == in.member.size() + 2 && lit.dst.port.starts_with(in.member + "."))
                    take(lit.value.bits, 4, false);   // one part of a vector input
            }
        }
    }
    for (const VariableWriteEdge& w : g.variable_writes) {
        if (w.source.kind != PlaceKind::RData) continue;
        // a string variable's table source is a text, copied up to its terminator
        if (w.referent.var_kind == VarKind::String) take(w.source.bits, 0, true);
        else if (w.source.width > 0) take(w.source.bits, w.source.width, false);
    }
}

std::string joined(const std::vector<std::string>& parts, std::string_view sep) {
    std::string out;
    for (const std::string& p : parts) out += (out.empty() ? "" : std::string(sep)) + p;
    return out;
}

std::string one_line(std::string s) {
    std::replace(s.begin(), s.end(), '\n', ' ');
    std::replace(s.begin(), s.end(), '\r', ' ');
    return s;
}

std::string count_of(std::size_t n, std::string_view one, std::string_view many) {
    return std::to_string(n) + " " + std::string(n == 1 ? one : many);
}

// What keeps an imported graph from being editable: everything it carries as Raw. Empty when nothing.
std::string raw_summary(const AuthoredGraph& g) {
    std::size_t operator_bodies = 0, other_nodes = 0;
    std::string first_other;
    for (const GraphNode& n : g.nodes) {
        if (!n.raw) continue;
        bool other = n.raw->reasons.empty();
        for (const std::string& why : n.raw->reasons) {
            if (why.find("computed by an operator chain") != std::string::npos) {
                ++operator_bodies;
            } else {
                other = true;
                if (first_other.empty()) first_other = why;
            }
        }
        other_nodes += other;
    }
    std::vector<std::string> parts;
    if (operator_bodies != 0) parts.push_back(count_of(operator_bodies, "body needs", "bodies need") + " the operator lift");
    if (other_nodes != 0) {
        parts.push_back(count_of(other_nodes, "node has", "nodes have") + " no editable form yet" +
                        (first_other.empty() ? std::string() : " (first: " + first_other + ")"));
    }
    if (!g.raw_functions.empty()) parts.push_back(count_of(g.raw_functions.size(), "function is", "functions are") + " carried raw");
    if (!g.raw_variables.empty()) parts.push_back(count_of(g.raw_variables.size(), "variable is", "variables are") + " carried raw");
    if (!g.raw_edges.empty()) {
        parts.push_back(count_of(g.raw_edges.size(), "exit link is", "exit links are") +
                        " carried raw (a Play Timeline leaving through a pin other than its default and Abort, which needs "
                        "per-node exit pins)");
    }
    return parts.empty() ? std::string() : "not editable yet, parts are carried as Raw: " + joined(parts, "; ");
}

// The divisions an operator body (`op:f;<step>;<step>...`, operands `#<step>`) runs, each spelled out with its operands.
std::vector<std::string> divisions(std::string_view body) {
    std::vector<std::string> steps, out;
    std::istringstream rest{std::string(body.substr(std::string_view("op:f;").size()))};
    for (std::string step; std::getline(rest, step, ';');) {
        std::istringstream words(step);
        std::string op, value, word;
        words >> op;
        value = op;
        while (words >> word) {
            const std::size_t operand = word.starts_with('#') ? std::strtoul(word.c_str() + 1, nullptr, 10) : steps.size();
            value += " (" + (operand < steps.size() ? steps[operand] : word) + ")";
        }
        if (op == "fdiv" || op == "fdivz") out.push_back(value);
        steps.push_back(std::move(value));
    }
    return out;
}

// Marks the vector argument that accessor input `input` of Call Function `node` feeds; false for any other input.
bool mark_separate_divides(ScriptGraph& g, u64 node, const std::string& input) {
    const auto n = std::ranges::find_if(g.nodes, [&](const NodeInstance& x) { return x.id.raw == node; });
    if (n == g.nodes.end() || n->type_class != "FLOW_CALLFUNCTION") return false;
    const auto value_of = [&](const std::string& name) {
        return std::ranges::find_if(n->port_values, [&](const auto& p) { return p.first == name; });
    };
    const auto called = value_of("call.function");
    if (called == n->port_values.end()) return false;
    const auto f = std::ranges::find_if(g.functions, [&](const FunctionDefinition& x) { return x.name_hash == called->second.bits; });
    if (f == g.functions.end()) return false;
    for (std::size_t k = 0; k < f->params.size(); ++k) {
        if (detail::vector_param_input(k, f->params[k].kind) != input) continue;
        const auto mark = value_of(detail::call_argument_port(f->params[k].name) + ".components");
        if (mark == n->port_values.end()) return false;
        mark->second.bits = detail::kSeparateDivides;
        return true;
    }
    return false;
}

// Stock computes a division two components of a vector argument have in common once, or once for each of them, and
// each run logs a zero divisor. The accessor's own code says which: it holds one divss per run. A Call Function's
// argument is marked for that form, any other input is refused. Returns the reason, or an empty text.
std::string separate_divides(ScriptGraph& g, const ScriptModule& m) {
    std::map<std::pair<u64, std::string>, std::vector<std::string>> vectors;   // node, input -> its components' divisions
    for (const ExpressionRoot& r : g.expression_roots) {
        const std::size_t dot = r.dst.port.rfind('.');
        if (dot == std::string::npos || !r.dst.port.starts_with("params_") || !r.body.starts_with("op:f;")) continue;
        std::vector<std::string>& all = vectors[{r.dst.node.raw, r.dst.port.substr(0, dot)}];
        std::ranges::move(divisions(r.body), std::back_inserter(all));
    }
    for (const auto& [input, all] : vectors) {
        if (std::set<std::string>(all.begin(), all.end()).size() == all.size()) continue;
        const Result<std::span<const u8>> code = m.function_body(detail::expression_symbol(NodeId{input.first}, input.second));
        if (!code.has_value()) continue;
        const std::vector<flow::Decoded> decoded = flow::decode(code.value());
        const auto runs = std::ranges::count_if(decoded, [](const flow::Decoded& d) { return d.insn.mnemonic == ZYDIS_MNEMONIC_DIVSS; });
        if (static_cast<std::size_t>(runs) != all.size()) continue;
        if (lift_kind_off("separate_divides") || !mark_separate_divides(g, input.first, input.second))
            return "not editable yet: " + hex64(input.first) + " (" + input.second + ") runs one division once for each component.";
    }
    return {};
}

NodeId own_stub(NodeId node) { return NodeId{(u64{1} << 32) | node.node_hash()}; }

// Leads the exits of the lifted graph where the changed table says; a cut one ends at the step's own exit stub. The lift
// pairs an exit's number with its name by where they lead, so those it could not tell apart are paired anew.
void change_exits(ScriptGraph& g, std::span<const LiftedExitEntry> stock, std::span<const LiftedExitEntry> changed) {
    using StepExit = std::pair<u64, u64>;   // step, number or name
    std::map<StepExit, u64> now;
    for (const LiftedExitEntry& e : changed) now.emplace(StepExit{e.from, e.pin_key}, e.to);
    std::set<StepExit> known;
    std::set<u64> touched;
    for (const LiftedExitEntry& e : stock) {
        known.emplace(e.from, e.pin_key);
        const auto at = now.find({e.from, e.pin_key});
        if (at == now.end() || at->second != e.to) touched.insert(e.from);
    }
    const auto leads_to = [&](NodeId from, u64 pin) {
        const auto at = now.find({from.raw, pin});
        return at == now.end() ? own_stub(from) : NodeId{at->second};
    };
    std::map<std::pair<u64, u64>, std::vector<ExecutionEdge*>> groups;   // what the lift could not tell apart: step, target
    for (ExecutionEdge& e : g.execution_edges)
        if (touched.contains(e.from.raw) && e.pin.has_ordinal && e.pin.has_name_hash && known.contains({e.from.raw, e.pin.name_hash}))
            groups[{e.from.raw, e.to.raw}].push_back(&e);
    for (auto& [key, edges] : groups) {
        const NodeId     from{key.first}, was{key.second};
        std::vector<u32> numbers;
        std::vector<u64> names;
        for (const ExecutionEdge* e : edges) numbers.push_back(e->pin.ordinal), names.push_back(e->pin.name_hash);
        std::map<u64, std::size_t> sharing;   // exits that lead to one step
        for (ExecutionEdge* e : edges) {
            const auto name = edges.size() == 1 || !e->pairing_arbitrary
                                  ? std::ranges::find(names, e->pin.name_hash)
                                  : std::ranges::find_if(names, [&](u64 n) { return leads_to(from, n) == leads_to(from, e->pin.ordinal); });
            const auto taken = name == names.end() ? names.begin() : name;
            e->pin.name_hash = *taken;
            names.erase(taken);
            const NodeId by_number = leads_to(from, e->pin.ordinal);
            e->to = by_number == was ? leads_to(from, e->pin.name_hash) : by_number;
            ++sharing[e->to.raw];
        }
        for (ExecutionEdge* e : edges) e->pairing_arbitrary = e->pairing_arbitrary && sharing[e->to.raw] > 1;
    }
    // A function starts where its entry's exit leads. An entry is led to by nothing.
    std::set<u64> led_to;
    for (const LiftedExitEntry& e : stock) led_to.insert(e.to);
    std::map<std::pair<u64, bool>, u64> starts;   // start, by the entry's second exit -> new start
    for (const LiftedExitEntry& e : stock) {
        if (led_to.contains(e.from) || (e.pin_key != kDefaultExitHash && e.pin_key != ~u64{0} && e.pin_key != kFunctionEntrySecondExitHash)) continue;
        const NodeId to = leads_to(NodeId{e.from}, e.pin_key);
        const u64    start = to.slot() == 1 ? 0 : to.raw;
        const auto [at, fresh] = starts.emplace(std::pair{e.to, e.pin_key == kFunctionEntrySecondExitHash}, start);
        if (!fresh && at->second != start) at->second = e.to;   // several entries lead there and not all were changed
    }
    const auto restart = [&](NodeId& start, bool second_exit) {
        if (const auto at = starts.find({start.raw, second_exit}); start.raw != 0 && at != starts.end()) start = NodeId{at->second};
    };
    for (FunctionDefinition& f : g.functions) {
        restart(f.start_node, false);
        if (f.full_k != 0) restart(f.full_start, true);
    }
}

// A changed wire may lead to another step's exit stub (a deleted last step hands on its own): the thread ends at
// either, and the importer knows an end as the step's own stub.
void end_at_own_stubs(ScriptGraph& g) {
    std::set<u64> ends;
    for (const NodeInstance& n : g.nodes)
        if (n.id.slot() == 1 && n.type_class == "FLOW_EXIT") ends.insert(n.id.raw);
    for (const ExecutionEdge& e : g.execution_edges) ends.erase(e.from.raw);
    for (ExecutionEdge& e : g.execution_edges)
        if (ends.contains(e.to.raw)) e.to = own_stub(e.from);
}

std::string lift_reason(std::vector<u8> container, u64 asset, const NodeCatalog& catalog, bool operator_lift,
                        void (*plant_flow)(FlowFacts&), std::span<const StockEdit> steps, StockGraphLift& out) {
    Result<ScriptModule> opened = ScriptModule::open(std::move(container), hex64(asset));
    if (!opened.has_value()) return "the script container does not open: " + opened.diagnostics().front().message;
    const ScriptModule& m = opened.value();

    std::vector<std::string> missing;
    FlowFacts flow = lift_flow_facts(m);
    if (plant_flow) plant_flow(flow);
    if (!flow.nodes.unrecognized.empty()) missing.push_back(unrecognized_summary(flow.nodes));
    for (const std::string& r : flow.header.residue) missing.push_back("graph entry not read: " + r);
    for (const std::string& r : flow.table_residue) missing.push_back("listener or function not read: " + r);
    if (const std::vector<std::string> entries = unmodelled_entries(m); !entries.empty()) {
        missing.push_back("no recognizer yet for its " + joined(entries, ", "));
    }
    if (!missing.empty()) return joined(missing, "; ");

    LiftFacts facts;
    facts.asset = foundation::id_name(asset, foundation::IdKind::Script);
    if (const Result<LiftStats> exits = lift_next_node(m, facts); !exits.has_value()) {
        return "exit table: " + exits.diagnostics().front().message;
    }
    // Every fact below describes the script as the game has it, so the changed steps come last.
    const Result<std::vector<LiftedExitEntry>> changed = apply_stock_edits(facts.exit_table, steps);
    if (!changed.has_value()) return "its changed steps: " + changed.diagnostics().front().message;
    std::string why;
    const OperatorLift ops = operator_lift ? lift_operators(m, catalog.expression_inputs()) : OperatorLift{};
    if (!add_data_facts(lift_data_edges(m), operator_lift ? &ops : nullptr, facts, why)) return why;
    Result<ScriptGraph> assembled = assemble_graph(facts);
    if (!assembled.has_value()) return "assemble: " + assembled.diagnostics().front().message;
    out.lifted = std::move(assembled.value());
    ScriptGraph& g = out.lifted;
    fill_pool(g, catalog.schema(), m);
    if (!apply_flow_facts(g, flow, out.applied, why)) return why;
    if (!steps.empty()) {
        change_exits(g, facts.exit_table, changed.value());
        end_at_own_stubs(g);
    }
    if (!lift_kind_off("separate_divides_refused")) {
        if (const std::string reason = separate_divides(g, m); !reason.empty()) return reason;
    }
    // A clip left Raw would compile without its clip wrapper, so stock's timeline would never run in ours.
    if (const std::vector<std::string> clips = carry_timeline_clips(g, lift_timeline_clips(m));
        !clips.empty() && !lift_kind_off("timeline_clip_uncarried_refuses")) {
        return joined(clips, "; ");
    }
    out.flow_applied = true;

    Result<ImportResult> imported = import_stock_graph(g, catalog, std::optional<u64>(asset));
    if (!imported.has_value()) return "import: " + imported.diagnostics().front().message;
    if (!imported.value().refusals.empty()) return "the graph importer cannot rebuild it yet: " + import_refusal_summary(imported.value().refusals);
    std::string text = serialize(imported.value().graph);
    const Result<AuthoredGraph> round = parse_graph(text);
    if (!round.has_value() || !(round.value() == imported.value().graph)) return "the imported graph does not survive its text form";
    out.graph = std::move(text);
    out.raw_only = true;
    return raw_summary(imported.value().graph);
}

LiftVersion image_identity() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&image_identity), &self)) {
        return {};
    }
    const auto* base = reinterpret_cast<const char*>(self);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return {static_cast<u32>(nt->FileHeader.TimeDateStamp), static_cast<u32>(nt->OptionalHeader.SizeOfImage)};
}

// The version line's text before the image identity: fixed for one lifter binary.
std::string lift_basis_text() {
    std::string kinds;
    for (const FlowKind& k : flow_node_kinds()) {
        if (k.recognized) kinds += (kinds.empty() ? "" : ",") + std::string(k.kind);
    }
    return "format " + std::to_string(kStockLiftFormat) + "; kinds " + kinds + "; image ";
}

constexpr std::string_view kUnknownImage = "unknown";

// "%08lx-%08lx" of (a, b), or "unknown" for {0, 0}: the bytes every cache file holds.
bool spells_image(std::string_view text, LiftVersion v) {
    if (v == LiftVersion{}) return text == kUnknownImage;
    return text.size() == 17 && text[8] == '-' && foundation::HexKey(v.a, foundation::kHex8).spells(text.substr(0, 8)) &&
           foundation::HexKey(v.b, foundation::kHex8).spells(text.substr(9));
}


// Stock gives each wired source output one accessor, named for its first reader: a set-variable wired
// from the same output as another node's input calls `expression_<other>_<port>` (its own `value`
// accessor only forwards there). Its value is fed by what feeds that one input, never the other node's
// remaining inputs.
void write_through_other_accessors(LiftFacts& facts) {
    std::set<PortKey> copied;   // (writer node, fed node|port)
    for (LiftedVariableWrite& w : facts.variable_writes) {
        if (w.source.kind != PlaceKind::Expression || !w.source.name.starts_with("expression_")) continue;
        const std::optional<std::string_view> digits = node_body_digits(w.body);
        if (!digits) continue;
        const std::string_view accessor = std::string_view(w.source.name).substr(11);
        const std::size_t bar = accessor.find('_');
        if (bar == 0 || bar == std::string_view::npos || bar + 1 == accessor.size()) continue;
        const std::string other = "node_" + std::string(accessor.substr(0, bar)), port(accessor.substr(bar + 1));
        const std::string own = "node_" + std::string(*digits);
        if (other == own) {
            // a set-variable's own accessor is its value under any name (an asset element's is `val`)
            if (port == "value") continue;
            w.source.name = "expression_" + std::string(*digits) + "_value";
            const auto rename = [&](auto& facts_into) {
                for (auto& f : facts_into) {
                    if (f.dst_node == own && (f.dst_port == port || f.dst_port.starts_with(port + "."))) f.dst_port.replace(0, port.size(), "value");
                }
            };
            rename(facts.data_edges);
            rename(facts.expression_roots);
            rename(facts.variable_edges);
            rename(facts.derived_bindings);
            continue;
        }
        // `port` itself, or one of its vector components `port.<member>`, becomes `value` or `value.<member>`
        const auto fed_port = [&](const std::string& node, const std::string& p) -> std::optional<std::string> {
            if (node != other) return std::nullopt;
            if (p == port) return std::string("value");
            if (p.size() > port.size() && p.starts_with(port) && p[port.size()] == '.') return "value" + p.substr(port.size());
            return std::nullopt;
        };
        w.source.name = "expression_" + std::string(*digits) + "_value";
        // a body may report its one write more than once
        if (!copied.insert({own, other + "|" + port}).second) continue;
        const std::size_t edges = facts.data_edges.size(), roots = facts.expression_roots.size(),
                          reads = facts.variable_edges.size(), derived = facts.derived_bindings.size();
        for (std::size_t k = 0; k < edges; ++k) {
            if (const auto p = fed_port(facts.data_edges[k].dst_node, facts.data_edges[k].dst_port)) {
                LiftedDataEdge e = facts.data_edges[k];
                e.dst_node = own;
                e.dst_class.clear();
                e.dst_port = *p;
                facts.data_edges.push_back(std::move(e));
            }
        }
        for (std::size_t k = 0; k < roots; ++k) {
            if (const auto p = fed_port(facts.expression_roots[k].dst_node, facts.expression_roots[k].dst_port))
                facts.expression_roots.push_back({own, *p, facts.expression_roots[k].body});
        }
        for (std::size_t k = 0; k < reads; ++k) {
            if (const auto p = fed_port(facts.variable_edges[k].dst_node, facts.variable_edges[k].dst_port))
                facts.variable_edges.push_back({facts.variable_edges[k].var, own, *p});
        }
        for (std::size_t k = 0; k < derived; ++k) {
            if (const auto p = fed_port(facts.derived_bindings[k].dst_node, facts.derived_bindings[k].dst_port))
                facts.derived_bindings.push_back({own, *p, facts.derived_bindings[k].contributors});
        }
        // own `value` may tail-jump into the other accessor: its root is the value the copy now carries
        const bool carried = facts.data_edges.size() > edges || facts.expression_roots.size() > roots ||
                             facts.variable_edges.size() > reads || facts.derived_bindings.size() > derived;
        if (!carried || lift_kind_off("write_through_drops_own_root")) continue;
        const auto own_value = facts.expression_roots.begin() + static_cast<std::ptrdiff_t>(roots);
        facts.expression_roots.erase(std::remove_if(facts.expression_roots.begin(), own_value,
                                                    [&](const LiftedExpressionRoot& r) {
                                                        return r.dst_node == own &&
                                                               (r.dst_port == "value" || r.dst_port.starts_with("value."));
                                                    }),
                                     own_value);
    }
}

}  // namespace

void fill_literal_pool(ScriptGraph& g, const SchemaTable& schema, const ScriptModule& m) { fill_pool(g, schema, m); }

bool add_data_facts(const DataEdgeLift& lift, const OperatorLift* ops, LiftFacts& facts, std::string& why) {
    for (const DataBodyRow& b : lift.bodies) {
        if (!b.error.empty()) {
            why = "data lift could not analyse " + b.proc + ": " + b.error;
            return false;
        }
        facts.bodies.push_back(LiftedBody{b.proc, b.locals});
    }
    // Stock's per-node trace ("<Class>(<id>) executed ..." at level 2) is written from the node's own body;
    // codegen emits only the engine's level-8 messages, so a recompile would drop the other calls.
    // codegen writes the lifted calls back (LiftFacts::traces); one the lift could not read is refused.
    // An accessor writes the traces of the engine nodes it runs, and accessors that share a node each run it:
    // the node's calls are carried once, and two accessors that trace one node differently are refused.
    // An accessor whose traces cannot all be carried is left to the logging-copy refusal below.
    std::map<u64, std::vector<TraceCall>> accessor_traces;
    const auto computed_text = [&](const DataBodyRow& b, const TraceArg& a) -> const std::string* {
        if (ops == nullptr) return nullptr;
        const auto body = ops->log_arguments.find(b.proc);
        if (body == ops->log_arguments.end()) return nullptr;
        const auto at = body->second.find(a.value);
        return at == body->second.end() ? nullptr : &at->second;
    };
    // every value its log lines compute was read; a line an accessor opens with has no engine step to compute it after
    const auto reads_computed = [&](const DataBodyRow& b) {
        const auto unread = [&](const TraceArg& a) { return a.kind == TraceArg::Kind::Computed && computed_text(b, a) == nullptr; };
        const auto computes = [](const TraceArg& a) { return a.kind == TraceArg::Kind::Computed; };
        return std::ranges::none_of(b.trace, [&](const TraceCall& c) { return std::ranges::any_of(c.args, unread); }) &&
               std::ranges::none_of(b.head_trace, [&](const TraceCall& c) { return std::ranges::any_of(c.args, computes); });
    };
    const auto carries_traces = [&](const DataBodyRow& b) {
        return b.trace_error.empty() && reads_computed(b) && std::ranges::none_of(b.log_levels, [](i64 level) { return level < 0; });
    };
    for (const DataBodyRow& b : lift.bodies) {
        const bool accessor = b.proc.starts_with("expression_");
        if (accessor && !carries_traces(b)) continue;
        for (const i64 level : b.log_levels) {
            if (level == 8) continue;
            if (level >= 0 && b.trace_error.empty() && reads_computed(b) && (accessor || b.proc.starts_with("execute_node_"))) continue;
            why = b.proc + " calls write_log at level " + (level < 0 ? std::string("?") : std::to_string(level)) +
                  (b.trace_error.empty() ? std::string(", a trace the recompile does not emit")
                                         : ", a trace the lift cannot carry: " + b.trace_error);
            return false;
        }
        if (!accessor) {
            facts.traces.insert(facts.traces.end(), b.trace.begin(), b.trace.end());
            continue;
        }
        std::map<u64, std::vector<TraceCall>> own;
        for (TraceCall c : b.trace) {
            for (TraceArg& a : c.args) {
                if (a.kind != TraceArg::Kind::Computed) continue;
                a.text = *computed_text(b, a);
                a.value = 0;
            }
            own[c.node].push_back(std::move(c));
        }
        for (auto& [node, calls] : own) {
            const auto [seen, fresh] = accessor_traces.try_emplace(node, std::move(calls));
            if (!fresh && seen->second != calls) {
                why = b.proc + " traces engine node " + hex64(node) + " with calls another accessor writes differently";
                return false;
            }
        }
    }
    for (const auto& [node, calls] : accessor_traces) facts.traces.insert(facts.traces.end(), calls.begin(), calls.end());
    // A trace an accessor opens with is written by each node input the accessor computes, first in that input's
    // accessor. Another accessor that runs it in place would lose the trace, so that is refused.
    const auto calls_in_place = [&](const std::string& proc, const std::string& callee) {
        return std::ranges::any_of(lift.bodies, [&](const DataBodyRow& body) {
            return body.proc == proc && std::ranges::find(body.called_accessors, callee) != body.called_accessors.end();
        });
    };
    for (const DataBodyRow& b : lift.bodies) {
        if (b.head_trace.empty() || !carries_traces(b)) continue;
        // an accessor that tail-jumps into b returns b's value, which the op lift computes in place in it: the
        // inputs that accessor feeds are b's too, and codegen writes the trace in their accessors
        std::set<std::string> computing{b.proc};
        if (!lift_kind_off("accessor_trace_tail_jump")) {
            const std::string returns_b = "expr:" + b.proc;
            for (const WiredPortRow& w : lift.wired_port_edges)
                if (w.source == returns_b && !calls_in_place(w.proc, b.proc)) computing.insert(w.proc);
        }
        std::set<std::pair<std::string, std::string>> inputs;
        for (const RootEdgeRow& r : lift.root_edges)
            if (computing.contains(r.expr)) inputs.insert({r.dst_node, r.dst_port.value_or(std::string{})});
        for (const WiredPortRow& w : lift.wired_port_edges)
            if (computing.contains(w.proc)) inputs.insert({w.dst_node, w.dst_port});
        if (inputs.empty()) {
            why = b.proc + " opens with a write_log trace, and no node input takes its value";
            return false;
        }
        for (const DataBodyRow& caller : lift.bodies) {
            if (std::ranges::find(caller.called_accessors, b.proc) == caller.called_accessors.end()) continue;
            // a node's execute running the accessor of one of its own inputs is that node reading the input, which
            // codegen's execute does by calling the accessor the trace is written in
            const std::string caller_node = caller.proc.starts_with("execute_node_") ? caller.proc.substr(8) : std::string{};
            const bool own_input = !caller_node.empty() && !lift_kind_off("accessor_trace_own_execute") &&
                                   std::ranges::any_of(inputs, [&](const auto& in) { return in.first == caller_node; });
            if (!own_input) {
                why = b.proc + " opens with a write_log trace, and " + caller.proc + " runs it in place";
                return false;
            }
        }
        for (const auto& [node, port] : inputs) {
            u64 id = 0;
            const std::string_view hex = node.starts_with("node_") ? std::string_view(node).substr(5) : std::string_view{};
            const auto [parsed_end, parse_error] = std::from_chars(hex.data(), hex.data() + hex.size(), id, 16);
            if (hex.empty() || parse_error != std::errc{} || parsed_end != hex.data() + hex.size() || port.empty()) {
                why = b.proc + " opens with a write_log trace, and its value goes to " + node + "." + port + ", which is no node input";
                return false;
            }
            for (TraceCall c : b.head_trace) {
                c.node = id;
                c.accessor = port;
                facts.traces.push_back(std::move(c));
            }
        }
    }
    // An accessor that logs (stock's "<Class>(<id>) executed | ..." trace) reads as a plain copy to the data
    // lift, which would drop the log: only an operator lift accounts for every call in a body. Its ports
    // root at the body itself, which the import refuses by node.
    std::set<std::string> logging_copies;
    for (const DataBodyRow& b : lift.bodies) {
        if (!b.writes_log || !b.proc.starts_with("expression_")) continue;
        // its engine nodes' traces, the only logs left here other than realdiv's, are carried above
        if (carries_traces(b) && std::ranges::none_of(b.log_levels, [](i64 level) { return level == 8; })) continue;
        const bool vector_lifted = ops != nullptr && ops->vector_ops.contains(b.proc) && !ops->vector_ops.at(b.proc).empty();
        // the operator lift steps over a trace call, leaving it to the carry above, and accounts only for
        // realdiv's: an accessor it lifts (alone or in place in a caller) with a trace that is not carried
        // would recompile without the log
        const bool only_divide_logs = std::ranges::all_of(b.log_levels, [](i64 level) { return level == 8; });
        const bool op_lifted = ops != nullptr && (ops->ops.contains(b.proc) || vector_lifted);
        if (op_lifted && !carries_traces(b) && !only_divide_logs && !lift_kind_off("op_lift_uncarried_trace_refused")) {
            why = b.proc + " is lifted by operators but writes a trace the lift cannot carry" +
                  (b.trace_error.empty() ? std::string{} : ": " + b.trace_error);
            return false;
        }
        if (op_lifted) continue;
        // the divide is an engine input's value, which roots at that input: what the body returns is still a plain copy
        if (ops != nullptr && only_divide_logs && ops->divide_accounted_copies.contains(b.proc) && !lift_kind_off("root_divide_accounted_copy"))
            continue;
        logging_copies.insert(b.proc);
    }
    std::set<PortKey> logging_roots;
    const auto root_logging_copy = [&](const std::string& proc, const std::string& node, const std::string& port) {
        if (!logging_copies.contains(proc)) return false;
        if (logging_roots.insert({node, port}).second) facts.expression_roots.push_back({node, port, proc});
        return true;
    };

    std::map<PortKey, std::set<std::string>> derived_procs;   // port -> bodies deriving it
    std::map<PortKey, std::set<std::string>> edge_procs;      // port -> bodies tracing a node edge into it
    for (const DataEdgeRow& e : lift.data_edges) {
        if (root_logging_copy(e.proc, e.dst_node, e.dst_port.value_or(std::string{}))) continue;
        if (!e.derived) {
            edge_procs[{e.dst_node, e.dst_port.value_or(std::string{})}].insert(e.proc);
            facts.data_edges.push_back({e.src_node, e.src_class, e.src_port.value_or(std::string{}), e.dst_node, e.dst_class,
                                        e.dst_port.value_or(std::string{})});
            continue;
        }
        LiftedDerivedBinding d{e.dst_node, e.dst_port.value_or(std::string{}), {}};
        d.contributors.resize(e.contributors.size());
        for (std::size_t i = 0; i < e.contributors.size(); ++i) {
            if (!read_place(e.contributors[i], d.contributors[i], why)) return false;
        }
        derived_procs[{d.dst_node, d.dst_port}].insert(e.proc);
        facts.derived_bindings.push_back(std::move(d));
    }
    std::map<PortKey, std::set<std::string>> variable_procs;   // port -> bodies reading a variable into it
    std::set<std::array<std::string, 3>> component_roots;      // (node, port, body) of each one-leaf lane root below
    // The compiler ran a node's own vector accessor inside its execute body: the data lift follows the variable through
    // it, but the accessor computes a part (a height clamped to its maximum), so the accessor's parts are the input.
    const auto accessor_computes = [&](const VariableEdgeRow& v) {
        if (ops == nullptr || !v.component.empty() || !v.dst_port || !v.proc.starts_with("execute_node_") ||
            v.dst_node != "node_" + v.proc.substr(13) || lift_kind_off("inlined_vector_accessor_parts"))
            return false;
        const std::string accessor = "expression_" + v.proc.substr(13) + "_" + *v.dst_port;
        const auto parts = ops->vector_ops.find(accessor);
        return parts != ops->vector_ops.end() &&
               std::ranges::any_of(parts->second, [&](const auto& p) { return p.second != "f;var " + v.var + "." + p.first; }) &&
               std::ranges::any_of(lift.wired_port_edges, [&](const WiredPortRow& w) {
                   return w.proc == accessor && w.dst_node == v.dst_node && w.dst_port == *v.dst_port;
               });
    };
    for (const VariableEdgeRow& v : lift.variable_edges) {
        if (accessor_computes(v)) continue;
        if (root_logging_copy(v.proc, v.dst_node, v.dst_port.value_or(std::string{}))) continue;
        if (!v.component.empty()) {   // one lane of a vector variable has no edge form: a one-leaf float root
            LiftedExpressionRoot root{v.dst_node, v.dst_port.value_or(std::string{}), "op:f;var " + v.var + "." + v.component};
            component_roots.insert({root.dst_node, root.dst_port, root.body});
            facts.expression_roots.push_back(std::move(root));
            continue;
        }
        facts.variable_edges.push_back({v.var, v.dst_node, v.dst_port.value_or(std::string{})});
        variable_procs[{v.dst_node, v.dst_port.value_or(std::string{})}].insert(v.proc);
    }
    for (const VariableWriteRow& w : lift.variable_writes) {
        LiftedVariableWrite lw{w.var, w.proc, {}};
        if (!read_place(w.source, lw.source, why)) return false;
        facts.variable_writes.push_back(std::move(lw));
    }
    for (const ConstantRow& c : lift.constants) {
        LiftedConstant lc;
        lc.dst_node = c.dst_node;
        lc.dst_port = c.dst_port.value_or(std::string{});
        lc.is_rdata = c.is_rdata;
        lc.bits = c.bits;
        lc.store_rva = c.addr;
        facts.constants.push_back(std::move(lc));
    }

    // From here on this is ingest's root and wired-port assembly, with lift_operators in place of the
    // committed ops/<asset>.json. A root whose body the operator lift read carries the DAG (`op:...`);
    // any other keeps its procedure name, which graph_import refuses by node.
    const auto root_body = [&](const std::string& proc) -> std::string {
        if (ops == nullptr) return proc;
        const auto it = ops->ops.find(proc);
        return it == ops->ops.end() ? proc : "op:" + it->second;
    };
    // A vector body is lifted per float member; each member roots at the component port `<port>.<member>`.
    std::set<PortKey> vector_ports;
    // stock inlined an accessor returning its own argument into every caller, which stores the input's literal in
    // its place: with nothing left calling it, the port is that literal, never a root
    const auto inlined_argument_return = [&](const std::string& proc) {
        return ops != nullptr && ops->uncalled_argument_returns.contains(proc) && !lift_kind_off("uncalled_argument_return");
    };
    // the lanes the node's own body stores are that literal: they were taken for the accessor's buffer being set up
    for (const ConstantRow& c : lift.skipped_constants) {
        const std::string port = c.dst_port.value_or(std::string{});
        if (!c.proc.starts_with("execute_node_") || c.dst_node != "node_" + c.proc.substr(13) ||
            !inlined_argument_return("expression_" + c.proc.substr(13) + "_" + port.substr(0, port.find('.'))))
            continue;
        LiftedConstant lc;
        lc.dst_node = c.dst_node;
        lc.dst_port = port;
        lc.is_rdata = c.is_rdata;
        lc.bits = c.bits;
        lc.store_rva = c.addr;
        facts.constants.push_back(std::move(lc));
    }
    const auto vector_lifted = [&](const std::string& proc) {
        if (ops == nullptr) return false;
        const auto it = ops->vector_ops.find(proc);
        return it != ops->vector_ops.end() && !it->second.empty();
    };
    const auto push_vector_root = [&](const std::string& proc, const std::string& dst_node, const std::string& dst_port) {
        if (ops == nullptr) return false;
        const auto it = ops->vector_ops.find(proc);
        if (it == ops->vector_ops.end() || it->second.empty()) return false;
        std::string port = dst_port;
        if (it->second.contains("elementtype")) {   // the data lift also names an asset element's accessor at each part (stringid_asset_name)
            port = proc.substr(proc.find('_', std::string_view("expression_").size()) + 1);
            if (vector_ports.contains({dst_node, port})) return true;
        }
        for (const auto& [member, dag] : it->second) facts.expression_roots.push_back({dst_node, port + "." + member, "op:" + dag});
        vector_ports.insert({dst_node, port});
        return true;
    };

    std::map<std::string, std::vector<std::string_view>> body_results;   // proc|dst_node|dst_port -> sources
    for (const WiredPortRow& w : lift.wired_port_edges) body_results[w.proc + "|" + w.dst_node + "|" + w.dst_port].push_back(w.source);
    const auto single_output = [&](const std::string& key) -> std::optional<std::array<std::string, 3>> {
        const auto it = body_results.find(key);
        if (it == body_results.end()) return std::nullopt;
        std::optional<std::array<std::string, 3>> port;
        for (const std::string_view src : it->second) {
            if (src == "unknown") continue;
            const std::vector<std::string_view> f = split(src, ':');
            if (f[0] != "node" || f.size() != 4 || f[3] == "-") return std::nullopt;
            const std::array<std::string, 3> p{std::string(f[1]), std::string(f[2]), std::string(f[3])};
            if (port && *port != p) return std::nullopt;
            port = p;
        }
        return port;
    };
    // A source the data lift could not name is a path that only a plain copy can leave out: where the operator lift
    // refused the body for another reason, that path computes a value (156208a7's c8433de7 sin/lerp chain).
    const auto single_variable = [&](const std::string& proc, const std::vector<std::string_view>& sources) -> std::optional<std::string> {
        bool refused = false;
        if (ops != nullptr && !lift_kind_off("refused_body_unknown_source")) {
            const auto un = ops->unlifted.find(proc);
            refused = un != ops->unlifted.end() && un->second != "not an operator (a plain copy)";
        }
        std::optional<std::string> var;
        for (const std::string_view src : sources) {
            if (src == "unknown") {
                if (refused) return std::nullopt;
                continue;
            }
            const std::vector<std::string_view> f = split(src, ':');
            if (f[0] != "var" || f.size() != 2) return std::nullopt;
            if (var && *var != f[1]) return std::nullopt;
            var = std::string(f[1]);
        }
        return var;
    };
    // The data-edge lift sees a whole text-variable copy only as a byte loop; the operator lift names the variable.
    // Where no single source reading names it, an expression (a STRINGCONDITION folded to one arm) stands between
    // the variable and the port, so it roots as the copy, not as a variable wire: stock's compiler ignores a text
    // port's variable wire (codegen_text_port_literal_wins) but passes what an expression computes.
    const auto text_copy_root = [&](const std::string& proc) -> std::optional<std::string> {
        if (ops == nullptr || lift_kind_off("root_text_variable_copy")) return std::nullopt;
        const auto it = ops->text_copies.find(proc);
        if (it == ops->text_copies.end()) return std::nullopt;
        return "op:s;var " + it->second;
    };
    // A whole copy of an engine output that no source reading names: the operator lift read which output it is.
    const auto port_copy_root = [&](const std::string& proc) -> std::optional<std::string> {
        if (ops == nullptr) return std::nullopt;
        const auto it = ops->port_copies.find(proc);
        if (it == ops->port_copies.end()) return std::nullopt;
        return "op:" + it->second;
    };

    std::set<std::string> text_copy_roots;   // accessors rooted as a whole text-variable copy
    for (const RootEdgeRow& r : lift.root_edges) {
        const std::string dst_port = r.dst_port.value_or(std::string{});
        if (inlined_argument_return(r.expr) || root_logging_copy(r.expr, r.dst_node, dst_port) ||
            push_vector_root(r.expr, r.dst_node, dst_port))
            continue;
        // A lifted operator is exact; the single-source reading skips the sources it could not name.
        std::string body = root_body(r.expr);
        // a whole text copy roots only where the single-source reading cannot name the output it copies
        const bool text_copy = body.starts_with("op:s;port ") && body.find(';', 5) == std::string::npos;
        if (!body.starts_with("op:") || text_copy) {
            const std::string key = r.expr + "|" + r.dst_node + "|" + dst_port;
            if (const auto src = single_output(key)) {
                facts.data_edges.push_back({(*src)[0], (*src)[1], (*src)[2], r.dst_node, r.dst_class, dst_port});
                continue;
            }
            // an accessor that returns one variable unchanged is that variable's read
            const auto sources = body_results.find(key);
            if (sources != body_results.end() && !lift_kind_off("root_variable_copy")) {
                // The step stores what this accessor returns: a text it copies is passed, where a text port ignores
                // the variable wire stock's compiler inlined (codegen_text_port_literal_wins).
                const bool called_copy = !lift_kind_off("root_called_text_copy") && text_copy_root(r.expr).has_value();
                const auto var = called_copy ? std::nullopt : single_variable(r.expr, sources->second);
                if (var) {
                    facts.variable_edges.push_back({*var, r.dst_node, dst_port});
                    continue;
                }
            }
            if (auto copy = text_copy_root(r.expr)) {
                body = std::move(*copy);
                text_copy_roots.insert(r.expr);
            } else if (auto port = port_copy_root(r.expr)) {
                body = std::move(*port);
            }
        }
        facts.expression_roots.push_back({r.dst_node, dst_port, std::move(body)});
    }

    // An operator an accessor computes into an engine node's input roots at that input. Two bodies
    // disagreeing on one input leave it unset, which codegen refuses by name.
    std::map<PortKey, std::optional<std::string>> input_ops;
    if (ops != nullptr) {
        for (const auto& [proc, per_body] : ops->inputs) {
            for (const auto& [key, dag] : per_body) {
                const std::size_t bar = key.find('|');
                if (bar == std::string::npos) {
                    why = "operator lift: the input `" + key + "` of " + proc + " is not node|port";
                    return false;
                }
                std::string body = "op:" + dag;
                const auto [at, fresh] = input_ops.emplace(PortKey{key.substr(0, bar), key.substr(bar + 1)}, body);
                if (!fresh && at->second != body) at->second.reset();
            }
        }
        for (const auto& [node, ports] : ops->order) facts.accessor_orders.push_back({node, ports});
        // the bodies that inline a node must agree on the order its inputs run in
        std::map<std::string, std::optional<std::vector<std::string>>> inlined;
        for (const auto& [proc, per_node] : ops->input_orders) {
            for (const auto& [node, ports] : per_node) {
                if (ops->order.contains(node)) continue;
                const auto [at, fresh] = inlined.emplace(node, ports);
                if (!fresh && at->second != ports) at->second.reset();
            }
        }
        for (auto& [node, ports] : inlined) {
            if (ports) facts.accessor_orders.push_back({node, std::move(*ports)});
        }
    }
    // A node with no execute_node of its own was inlined into the readers that pull it, which evaluate its
    // inputs in instruction order. Readers that disagree leave the node unordered.
    if (!lift_kind_off("inlined_input_order")) {
        std::map<std::string, std::map<std::string, std::vector<std::pair<u32, std::string>>>> traced;   // node -> proc -> (addr, port)
        for (const DataEdgeRow& e : lift.data_edges) {
            if (!e.derived) traced[e.dst_node][e.proc].emplace_back(e.addr, e.dst_port.value_or(std::string{}));
        }
        std::set<std::string> ordered;
        for (const LiftedAccessorOrder& o : facts.accessor_orders) ordered.insert(o.node);
        for (auto& [node, by_proc] : traced) {
            if (ordered.contains(node)) continue;
            std::optional<std::vector<std::string>> agreed;
            bool same = true;
            for (auto& [proc, rows] : by_proc) {
                std::sort(rows.begin(), rows.end());
                std::vector<std::string> ports;
                for (const auto& [addr, port] : rows) {
                    if (std::find(ports.begin(), ports.end(), port) == ports.end()) ports.push_back(port);
                }
                same = same && (!agreed || *agreed == ports);
                agreed = std::move(ports);
            }
            if (same && agreed->size() >= 2) facts.accessor_orders.push_back({node, std::move(*agreed)});
        }
    }
    // the constant the accessor's caller passes it is that input's literal, which no store in the accessor shows
    std::erase_if(input_ops, [&](const auto& op) {
        constexpr std::string_view kConstant = "op:f;f ";
        const auto& [port, body] = op;
        if (!body || !body->starts_with(kConstant) || body->size() != kConstant.size() + 8) return false;
        std::erase_if(facts.constants, [&](const LiftedConstant& c) { return c.dst_node == port.first && c.dst_port == port.second; });
        LiftedConstant literal;
        literal.dst_node = port.first;
        literal.dst_port = port.second;
        literal.bits = std::stoul(body->substr(kConstant.size()), nullptr, 16);
        facts.constants.push_back(std::move(literal));
        return true;
    });
    // an output copied whole into an input roots there only where no data edge already feeds that input
    std::set<PortKey> edge_fed;
    for (const auto& e : facts.data_edges) edge_fed.insert({e.dst_node, e.dst_port});
    for (auto& [port, body] : input_ops) {
        const bool whole_copy = body && body->find(";port ") == 4 && body->find(';', 5) == std::string::npos;
        // a data edge names a vector output without saying which lane a number input takes: there the operator is exact
        const bool one_lane = ops->single_lane_inputs.contains(port.first + "|" + port.second) && !lift_kind_off("input_op_single_lane");
        if (whole_copy && edge_fed.count(port) && !one_lane) body.reset();
        // a text variable copied whole is a variable edge, as the data-edge lift writes the ones it can read
        if (body && body->starts_with("op:s;var ") && body->find(';', 5) == std::string::npos) {
            const bool fed = edge_fed.count(port) || std::any_of(facts.variable_edges.begin(), facts.variable_edges.end(), [&](const LiftedVariableEdge& e) {
                return e.dst_node == port.first && e.dst_port == port.second;
            });
            if (!fed) {
                facts.variable_edges.push_back({body->substr(9), port.first, port.second});
                std::erase_if(facts.expression_roots, [&](const LiftedExpressionRoot& r) {
                    return r.dst_node == port.first && r.dst_port == port.second && !r.body.starts_with("op:");
                });
            }
            body.reset();
        }
    }
    // one number per part of a vector input: the data-edge lift names the first part's source for the whole input
    if (!lift_kind_off("input_parts_over_edge")) {
        std::erase_if(facts.data_edges, [&](const LiftedDataEdge& e) {
            const auto first = input_ops.find({e.dst_node, e.dst_port + ".x"});
            return first != input_ops.end() && first->second.has_value();
        });
    }
    // a number variable in one part of a vector input is a variable edge where the data-edge lift reads the input
    std::erase_if(input_ops, [&](const auto& op) {
        const auto& [port, body] = op;
        if (!body || !body->starts_with("op:f;var ") || body->find(';', 5) != std::string::npos) return false;
        const std::string whole = port.second.substr(0, port.second.rfind('.'));
        return std::any_of(facts.variable_edges.begin(), facts.variable_edges.end(), [&](const LiftedVariableEdge& e) {
            return e.dst_node == port.first && (e.dst_port == port.second || e.dst_port == whole);
        });
    });
    // The data lift roots an inlined node's input at the accessor stock inlined it into (9ef94a60:
    // INTTOSYMBOL's value_in at expression_e4e2c677_condition) when it cannot name the source; the
    // operator the op lift read for that input is exact, so it is the input's one source.
    if (!lift_kind_off("input_op_over_accessor_root")) {
        std::erase_if(facts.expression_roots, [&](const LiftedExpressionRoot& r) {
            const auto op = input_ops.find({r.dst_node, r.dst_port});
            return op != input_ops.end() && op->second && !r.body.starts_with("op:");
        });
    }
    for (const auto& [port, body] : input_ops) {
        if (body) facts.expression_roots.push_back({port.first, port.second, *body});
    }
    // the operator is exact where the data-edge lift saw one source (2b444fba's REALROUND into REALTOSTRING)
    if (!lift_kind_off("input_op_over_edge")) {
        std::erase_if(facts.data_edges, [&](const LiftedDataEdge& e) {
            const auto at = input_ops.find({e.dst_node, e.dst_port});
            return at != input_ops.end() && at->second.has_value();
        });
    }

    // A derived binding is the value of an operator the dataflow could not name. Where the operator lift
    // named it, as an accessor's root or an engine input, the operator is the port's source.
    std::set<PortKey> op_ports;
    for (const auto& [port, body] : input_ops) op_ports.insert(port);
    std::set<PortKey> rooted_ports;   // every port some accessor or root fills
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        PortKey port{key.substr(a + 1, b - a - 1), key.substr(b + 1)};
        if (key.starts_with("expression_") && root_body(key.substr(0, a)).starts_with("op:")) op_ports.insert(port);
        // a vector body lifted per lane roots at the port's components (push_vector_root), not at a binding
        if (key.starts_with("expression_") && vector_lifted(key.substr(0, a)) && !lift_kind_off("vector_root_over_derived"))
            op_ports.insert(port);
        rooted_ports.insert(std::move(port));
    }
    for (const RootEdgeRow& r : lift.root_edges) rooted_ports.insert({r.dst_node, r.dst_port.value_or(std::string{})});
    // A port no accessor fills belongs to a node the compiler inlined whole into the bodies that read it:
    // where each of those bodies is lifted, the operator holds the value and the port is never read alone.
    // A variable read into such a port of a node no operator reads (a STRINGCONDITION's `condition`) is the
    // lifted operator's `var` leaf: the node was compiled whole into the operator.
    const auto inlined_into_lifted = [&](const PortKey& port, const std::map<PortKey, std::set<std::string>>& by_port) {
        if (rooted_ports.contains(port)) return false;
        const auto procs = by_port.find(port);
        return procs != by_port.end() && std::all_of(procs->second.begin(), procs->second.end(), [&](const std::string& proc) {
                   // the copied text is all a body rooted as a text copy returns: a STRINGCONDITION it folded to one
                   // arm was compiled into it
                   if (root_body(proc).starts_with("op:") || text_copy_roots.contains(proc)) return true;
                   if (ops == nullptr) return false;
                   // a body walked to its end that copies one output: what else it computed went to engine inputs.
                   // The engine node owning those inputs is not among them: its other ports are still read alone.
                   const auto un = ops->unlifted.find(proc);
                   const auto in = ops->inputs.find(proc);
                   if (un != ops->unlifted.end() && un->second == "not an operator (a plain copy)" && in != ops->inputs.end() &&
                       !in->second.empty() &&
                       std::none_of(in->second.begin(), in->second.end(),
                                    [&](const auto& input) { return input.first.starts_with(port.first + "|"); }) &&
                       !lift_kind_off("inlined_into_inputs"))
                       return true;
                   if (lift_kind_off("inlined_vector_operands")) return false;
                   const auto vec = ops->vector_ops.find(proc);
                   return vec != ops->vector_ops.end() && !vec->second.empty();
               });
    };
    std::erase_if(facts.derived_bindings, [&](const LiftedDerivedBinding& d) {
        const PortKey port{d.dst_node, d.dst_port};
        return op_ports.contains(port) || inlined_into_lifted(port, derived_procs);
    });
    std::set<std::string> read_nodes;
    if (ops != nullptr) {
        for (const auto& [proc, dag] : ops->ops) add_port_reads(dag, read_nodes);
        for (const auto& [proc, members] : ops->vector_ops) {
            for (const auto& [member, dag] : members) add_port_reads(dag, read_nodes);
        }
        for (const auto& [proc, inputs] : ops->inputs) {
            for (const auto& [port, dag] : inputs) add_port_reads(dag, read_nodes);
        }
    }
    // An accessor copying one node's output whole pulls that node alone, through the edge the root pass adds
    // below, so the node's own input edges stay (an inlined IsGhost whose actor the op lift cannot type).
    if (!lift_kind_off("copied_output_reads_node")) {
        for (const auto& [key, sources] : body_results) {
            const std::string proc = key.substr(0, key.find('|'));
            if (!proc.starts_with("expression_") || root_body(proc).starts_with("op:") || vector_lifted(proc)) continue;
            if (const auto src = single_output(key)) read_nodes.insert((*src)[0]);
        }
    }
    // A node no operator reads, whose every input edge was traced by lifted bodies only, was compiled whole
    // into those bodies: its edges are never pulled alone. A node still feeding a kept edge keeps its own.
    if (ops != nullptr && !lift_kind_off("inlined_operand_edges")) {
        std::map<std::string, bool> inlined_node;
        for (const LiftedDataEdge& e : facts.data_edges) {
            const bool inlined = !read_nodes.contains(e.dst_node) && inlined_into_lifted({e.dst_node, e.dst_port}, edge_procs);
            const auto [at, fresh] = inlined_node.emplace(e.dst_node, inlined);
            if (!fresh) at->second = at->second && inlined;
        }
        std::set<std::string> dropped;
        for (const auto& [node, inlined] : inlined_node) {
            if (inlined) dropped.insert(node);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const LiftedDataEdge& e : facts.data_edges) {
                if (!dropped.contains(e.dst_node) && dropped.erase(e.src_node) != 0) changed = true;
            }
        }
        std::erase_if(facts.data_edges, [&](const LiftedDataEdge& e) { return dropped.contains(e.dst_node); });
    }
    for (const LiftedDataEdge& e : facts.data_edges) read_nodes.insert(e.src_node);
    std::erase_if(facts.variable_edges, [&](const LiftedVariableEdge& e) {
        return !read_nodes.contains(e.dst_node) && inlined_into_lifted({e.dst_node, e.dst_port}, variable_procs);
    });

    std::set<PortKey> accessor_ports;
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        if (key.starts_with("expression_") && !inlined_argument_return(key.substr(0, a)))
            accessor_ports.insert({key.substr(a + 1, b - a - 1), key.substr(b + 1)});
    }
    for (const LiftedExpressionRoot& e : facts.expression_roots) accessor_ports.insert({e.dst_node, e.dst_port});
    for (const auto& [port, body] : input_ops) accessor_ports.insert(port);
    std::set<PortKey> covered = vector_ports;
    for (const LiftedDataEdge& e : facts.data_edges) covered.insert({e.dst_node, e.dst_port});
    for (const LiftedDerivedBinding& e : facts.derived_bindings) covered.insert({e.dst_node, e.dst_port});
    for (const LiftedVariableEdge& e : facts.variable_edges) {
        covered.insert({e.dst_node, e.dst_port});
        // an actor rebuilt from the variable's node id is the whole of its input's accessor
        if (e.dst_port.ends_with(".nodeid")) covered.insert({e.dst_node, e.dst_port.substr(0, e.dst_port.size() - 7)});
    }
    for (const LiftedConstant& e : facts.constants) {
        if (!accessor_ports.contains({e.dst_node, e.dst_port})) covered.insert({e.dst_node, e.dst_port});
    }
    for (const LiftedExpressionRoot& e : facts.expression_roots) covered.insert({e.dst_node, e.dst_port});
    for (const auto& [key, sources] : body_results) {
        const std::size_t a = key.find('|'), b = key.find('|', a + 1);
        const std::string proc = key.substr(0, a), dst_node = key.substr(a + 1, b - a - 1), dst_port = key.substr(b + 1);
        if (!proc.starts_with("expression_") || inlined_argument_return(proc) || !covered.insert({dst_node, dst_port}).second) continue;
        if (root_logging_copy(proc, dst_node, dst_port)) continue;
        std::string body = root_body(proc);
        if (push_vector_root(proc, dst_node, dst_port)) continue;
        if (body.starts_with("op:")) {
            facts.expression_roots.push_back({dst_node, dst_port, std::move(body)});
        } else if (const auto src = single_output(key)) {
            facts.data_edges.push_back({(*src)[0], (*src)[1], (*src)[2], dst_node, {}, dst_port});
        } else if (const auto var = single_variable(proc, sources)) {
            facts.variable_edges.push_back({*var, dst_node, dst_port});
        } else if (auto copy = text_copy_root(proc)) {
            facts.expression_roots.push_back({dst_node, dst_port, std::move(*copy)});
        } else if (auto port = port_copy_root(proc)) {
            facts.expression_roots.push_back({dst_node, dst_port, std::move(*port)});
        } else {
            facts.expression_roots.push_back({dst_node, dst_port, std::move(body)});
        }
    }
    // a vector accessor lifted per lane is each component's source: a lane the execute body reads from a
    // variable is that accessor inlined
    std::erase_if(facts.variable_edges, [&](const LiftedVariableEdge& e) {
        const std::size_t dot = e.dst_port.rfind('.');
        return dot != std::string::npos && vector_ports.contains({e.dst_node, e.dst_port.substr(0, dot)});
    });
    // ... and so is a lane the body copies from a vector variable's lane: the accessor's own lane root replaces it
    {
        std::map<PortKey, std::size_t> roots_at;
        for (const LiftedExpressionRoot& e : facts.expression_roots) ++roots_at[{e.dst_node, e.dst_port}];
        std::vector<LiftedExpressionRoot> kept;
        kept.reserve(facts.expression_roots.size());
        for (LiftedExpressionRoot& e : facts.expression_roots) {
            const std::size_t dot = e.dst_port.rfind('.');
            std::size_t& at_port = roots_at[{e.dst_node, e.dst_port}];
            if (dot != std::string::npos && vector_ports.contains({e.dst_node, e.dst_port.substr(0, dot)}) && at_port > 1 &&
                component_roots.contains({e.dst_node, e.dst_port, e.body})) {
                --at_port;
                continue;
            }
            kept.push_back(std::move(e));
        }
        facts.expression_roots = std::move(kept);
    }

    // A helper compiled whole into lifted bodies, one of its inputs through an accessor of its own (f762837d's
    // String Condition): each body's operator holds the accessor's value, and nothing reads the helper alone.
    if (ops != nullptr && !lift_kind_off("inlined_helper_accessor")) {
        std::map<std::string, bool> dissolved;
        for (const RootEdgeRow& r : lift.root_edges) {
            const bool lifted = r.proc.starts_with("expression_") && root_body(r.proc).starts_with("op:");
            const auto [at, fresh] = dissolved.emplace(r.dst_node, lifted);
            if (!fresh) at->second = at->second && lifted;
        }
        for (const LiftedDataEdge& e : facts.data_edges) dissolved.erase(e.src_node);
        for (const LiftedExpressionRoot& e : facts.expression_roots) {
            if (!e.body.starts_with("op:")) continue;
            std::set<std::string> read;
            add_port_reads(e.body.substr(3), read);
            for (const std::string& node : read) dissolved.erase(node);
        }
        for (const auto& [proc, inputs] : ops->inputs) {   // an engine node runs in the body itself
            for (const auto& [port, dag] : inputs) dissolved.erase(port.substr(0, port.find('|')));
        }
        const auto gone = [&](const auto& e) {
            const auto at = dissolved.find(e.dst_node);
            return at != dissolved.end() && at->second;
        };
        std::erase_if(facts.expression_roots, gone);
        std::erase_if(facts.data_edges, gone);
        std::erase_if(facts.variable_edges, gone);
        std::erase_if(facts.constants, gone);
    }

    // A set-variable whose own `value` accessor MSVC inlined into execute_node_<id> writes that accessor.
    // So does one that stores real variables into a vector's lanes: no whole variable of that kind is copied.
    std::set<std::pair<std::string, std::string>> inlined_value_writes;   // (body, variable)
    const auto variable_kind = [](std::string_view name) {   // `variable_<kind>_<hex>`
        const std::size_t from = std::string_view("variable_").size();
        return name.starts_with("variable_") ? name.substr(from, name.find('_', from) - from) : std::string_view{};
    };
    // a vector with a constant or computed lane beside a copied one, or lanes of two variables, is no whole copy either
    std::set<std::pair<std::string, std::string>> mixed_writes;
    if (!lift_kind_off("inlined_value_mixed_lanes")) {
        std::map<std::pair<std::string, std::string>, std::string> copied_from;
        for (const LiftedVariableWrite& w : facts.variable_writes) {
            const PlaceKind k = w.source.kind;
            if (k == PlaceKind::Referent && copied_from.try_emplace({w.body, w.var}, w.source.referent.name).first->second != w.source.referent.name)
                mixed_writes.insert({w.body, w.var});
            if (k == PlaceKind::Const || k == PlaceKind::RData || k == PlaceKind::Derived || k == PlaceKind::Unknown) mixed_writes.insert({w.body, w.var});
        }
    }
    for (LiftedVariableWrite& w : facts.variable_writes) {
        const bool copies_variable = w.source.kind == PlaceKind::Referent;
        if (!copies_variable && w.source.kind != PlaceKind::Derived && w.source.kind != PlaceKind::Unknown) continue;
        const std::optional<std::string_view> digits = node_body_digits(w.body);
        if (!digits) continue;
        const std::string id(*digits);
        const std::string accessor = "expression_" + id + "_value";
        const bool copied_whole = variable_kind(w.source.referent.name) == variable_kind(w.var) && !mixed_writes.contains({w.body, w.var});
        if (copies_variable && (copied_whole || !vector_lifted(accessor))) continue;
        if (!body_results.contains(accessor + "|node_" + id + "|value")) continue;
        w.source = {};
        w.source.kind = PlaceKind::Expression;
        w.source.name = accessor;
        inlined_value_writes.insert({w.body, w.var});
    }
    // The inlined accessor may materialise a bool on one arm (1 ... 0), which the
    // write lift reports as a constant store beside the unknown one; the node has one value, the accessor's.
    if (!lift_kind_off("inlined_value_drops_arm_constant")) {
        std::erase_if(facts.variable_writes, [&](const LiftedVariableWrite& w) {
            const bool constant = w.source.kind == PlaceKind::Const ||
                                  (w.source.kind == PlaceKind::RData && !lift_kind_off("inlined_value_drops_arm_table_constant"));
            return constant && inlined_value_writes.contains({w.body, w.var});
        });
    }
    if (!lift_kind_off("lift_accessor_argument_literal")) {
        // stock's caller loads an accessor's argument (a float in xmm1, a 64-bit value in rdx) with the input's own
        // literal, which the execute body stores into the input (and, where it inlines the accessor, then
        // overwrites with the computed value). An engine node inside the accessor may read it as an input
        // (0e197156's SYMBOLCONCAT value_l): the literal is then each caller's, at the port it calls the accessor for.
        const auto reads_argument = [](const std::string& body) {
            const std::string b = body + ";";
            return b.find(";farg 1;") != std::string::npos || b.find(";qarg 1;") != std::string::npos;
        };
        std::set<PortKey> argument_roots;
        for (const LiftedExpressionRoot& e : facts.expression_roots)
            if (reads_argument(e.body)) argument_roots.insert({e.dst_node, e.dst_port});
        std::set<std::string> argument_procs;
        if (ops != nullptr) {
            for (const auto& [proc, per_body] : ops->inputs)
                for (const auto& [key, dag] : per_body)
                    if (reads_argument(dag)) argument_procs.insert(proc);
        }
        for (const RootEdgeRow& r : lift.root_edges)
            if (argument_procs.contains(r.expr)) argument_roots.insert({r.dst_node, r.dst_port.value_or(std::string{})});
        std::set<PortKey> argued;
        const auto argue = [&](const std::string& node, const std::string& port, u64 bits, u32 addr) {
            if (!argument_roots.contains({node, port}) || !argued.insert({node, port}).second) return;
            LiftedConstant a;
            a.dst_node = node;
            a.dst_port = port;
            a.bits = bits;
            a.store_rva = addr;
            facts.accessor_arguments.push_back(std::move(a));
        };
        for (const LiftedConstant& c : facts.constants)
            if (!c.is_rdata) argue(c.dst_node, c.dst_port, c.bits, c.store_rva);
        for (const ConstantRow& c : lift.overwritten_constants) argue(c.dst_node, c.dst_port.value_or(std::string{}), c.bits, c.addr);
        // an execute body that inlines the accessor stores no literal at the port: it loads it straight into the
        // engine input the accessor stores its argument to, which the operator lift reads (ac4e9374's 23.5 rdef).
        // Nothing calls the accessor, so no root edge names it: the literal is the wired input it is named after,
        // an argument root because the accessor's engine input reads the argument.
        if (ops != nullptr && !lift_kind_off("op_inlined_caller_float_arg")) {
            for (const WiredPortRow& w : lift.wired_port_edges) {
                const auto lit = ops->float_args.find(w.proc);
                if (lit == ops->float_args.end() || !argument_procs.contains(w.proc)) continue;
                argument_roots.insert({w.dst_node, w.dst_port});
                argue(w.dst_node, w.dst_port, lit->second, 0);
            }
        }
    }
    std::erase_if(facts.constants, [&](const LiftedConstant& c) { return accessor_ports.contains({c.dst_node, c.dst_port}); });
    if (!lift_kind_off("write_through_other_accessor")) write_through_other_accessors(facts);
    return true;
}

LiftVersion stock_lift_version() { return image_identity(); }

std::ostream& operator<<(std::ostream& out, LiftVersion v) {
    out << lift_basis_text();
    if (v == LiftVersion{}) return out << kUnknownImage;
    return out << foundation::HexKey(v.a, foundation::kHex8) << '-' << foundation::HexKey(v.b, foundation::kHex8);
}

StockGraphLift lift_stock_graph(std::vector<u8> container, u64 asset, const NodeCatalog& catalog, bool keep_raw_graph, bool operator_lift,
                                void (*plant_flow)(FlowFacts&), std::span<const StockEdit> steps) {
    StockGraphLift out;
    out.reason = one_line(lift_reason(std::move(container), asset, catalog, operator_lift, plant_flow, steps, out));
    if (!out.reason.empty() && !(keep_raw_graph && out.raw_only)) out.graph.clear();
    return out;
}

StockLift lift_stock_script(std::vector<u8> container, u64 asset, const NodeCatalog& catalog, bool keep_raw_graph, bool operator_lift,
                            std::span<const StockEdit> steps) {
    const auto start = std::chrono::steady_clock::now();
    StockGraphLift lifted = lift_stock_graph(std::move(container), asset, catalog, keep_raw_graph, operator_lift, nullptr, steps);
    StockLift out;
    out.asset = asset;
    out.reason = std::move(lifted.reason);
    out.graph = std::move(lifted.graph);
    out.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return out;
}

std::string container_sha256(std::span<const u8> bytes) {
    unsigned char digest[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), digest,
                   sizeof digest) != 0) {
        return {};
    }
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char c : digest) {
        out += kDigits[c >> 4];
        out += kDigits[c & 15];
    }
    return out;
}

fs::path stock_lift_cache_file(const fs::path& dir, std::string_view sha256, u64 asset) {
    fs::path file = dir / std::string(sha256);
    file += fs::path() / foundation::HexKey(asset, foundation::kLiftFile);   // "<sha256>_%016llx.lift"
    return file;
}

static bool version_line_is(std::string_view line, LiftVersion version) {
    const std::string basis = "version\t" + lift_basis_text();
    return line.starts_with(basis) && spells_image(line.substr(basis.size()), version);
}

std::optional<StockLift> read_stock_lift_cache(const fs::path& file, LiftVersion version) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::string magic, version_line, asset_line, reason_line, graph_line;
    if (!std::getline(in, magic) || !std::getline(in, version_line) || !std::getline(in, asset_line) ||
        !std::getline(in, reason_line) || !std::getline(in, graph_line)) {
        return std::nullopt;
    }
    if (magic != kCacheMagic || !version_line_is(version_line, version) || !asset_line.starts_with("asset\t") ||
        !reason_line.starts_with("reason\t") || graph_line != "graph") {
        return std::nullopt;
    }
    StockLift out;
    const std::string_view asset_hex = std::string_view(asset_line).substr(6);
    const auto [end, ec] = std::from_chars(asset_hex.data(), asset_hex.data() + asset_hex.size(), out.asset, 16);
    if (ec != std::errc{} || end != asset_hex.data() + asset_hex.size()) return std::nullopt;
    out.reason = reason_line.substr(7);
    out.graph.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (out.reason.empty() == out.graph.empty()) return std::nullopt;   // exactly one of the two
    return out;
}

bool write_stock_lift_cache(const fs::path& file, LiftVersion version, const StockLift& lift) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path temp = file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << kCacheMagic << '\n'
            << "version\t" << version << '\n'
            << "asset\t" << foundation::HexKey(lift.asset, foundation::kHex16) << '\n'
            << "reason\t" << lift.reason << '\n'
            << "graph\n"
            << lift.graph;
        if (!out) return false;
    }
    fs::rename(temp, file, ec);
    return !ec;
}

std::string helper_survival_cause(const LiftFacts& facts, const OperatorLift& ops, NodeId node, std::string_view friendly) {
    if (lift_kind_off("helper_census_attribution")) return {};
    for (const LiftedBody& b : facts.bodies) {
        const auto failed = ops.unlifted.find(b.proc);
        if (failed == ops.unlifted.end()) continue;
        for (const LiftedLocal& l : b.locals) {
            const std::optional<ParsedLocalName> local = parse_local_name(l.name);
            if (local && !local->is_lambda_capture && local->node == node)
                return "helper " + std::string(friendly) + " inside " + b.proc + ": " + failed->second;
        }
    }
    return {};
}

}  // namespace echo::script
