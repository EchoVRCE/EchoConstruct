// mod_load --node-spec <corpus> <catalog> <exit_pins> <work> --case <asset>:<node>[:<label>] ...
//          [--mutate literal|wire|delay] [--keys-mutate no-src|upstream] [--new-from <label>] [--out <tsv>]
//          [--max-seconds S]
// (S3 P0, the slice spike.) Each case rebuilds one stock node and its producer closure in an empty graph
// through the editor's edit functions only, under an On Start (or inside a While body when stock runs it
// in one), compiles it the editor's way and runs it beside stock's execute_node_<id> in the lift oracle's
// per-node runner: its 6 passes and the delayed-init scenario, only that node's record compared.
// A mutant edits the slice (a literal value, the first wire, the delayed-init wait) and must differ.
// --new-from builds two NEW graphs from the named case's node types, compiles both, and tiers them by
// the proof keys the passing slices proved: a wired input with other values is proven, the same input
// fed a literal is unchecked. --keys-mutate breaks the key derivation for the must-fails.
#include "harness.hpp"
#include "oracle_fingerprint.hpp"

#include <echo/foundation/keys.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/recompile_oracle.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace es = echo::script;
namespace fs = std::filesystem;
using echo::u32;
using echo::u64;

struct Case {
    u64         asset{};
    u32         node{};
    std::string label;
};

enum class KeysMutant { None, NoSrc, Upstream };

std::string hex16(u64 v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string one_line(std::string s, std::size_t limit) {
    for (char& c : s) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return s.size() > limit ? s.substr(0, limit) + "..." : s;
}

bool keyed_role(es::NodeRole r) {
    return r == es::NodeRole::Bind || r == es::NodeRole::Expression || r == es::NodeRole::Operator;
}

// The node's flow position (grammar 4.3): a listener's entry, inside a function, inside a loop body, else thread.
std::string flow_position(const es::AuthoredGraph& g, u32 node) {
    for (const es::ExecLink& l : g.links) {
        const es::GraphNode* from = g.node(l.from);
        if (l.to == node && from && from->type == es::kOnEventType) return "listen";
    }
    bool in_loop = false;
    std::set<u32> seen{node};
    std::deque<u32> todo{node};
    while (!todo.empty()) {
        const u32 at = todo.front();
        todo.pop_front();
        for (const es::ExecLink& l : g.links) {
            if (l.to != at) continue;
            const es::GraphNode* from = g.node(l.from);
            if (from == nullptr) continue;
            if (from->type == "FunctionEntry") return "fn";
            // a loop's body links back to it, so walking on through it would put everything after the loop inside
            if (from->type == es::kWhileType || from->type == "ForLoop") {
                in_loop = in_loop || l.exit == 0;
                continue;
            }
            if (seen.insert(l.from).second) todo.push_back(l.from);
        }
    }
    return in_loop ? "loop" : "thread";
}

std::string delay_form(const es::AuthoredGraph& g, const es::NodeCatalog& cat, u32 node) {
    const es::GraphNode* n = g.node(node);
    if (!es::waits_for_delayinit(g, cat, node)) return "d0";
    return n->delayinit_early ? "de" : "d1";
}

// What feeds a producer: its literal values and the variables it reads (what N1 says a key must not carry).
std::string upstream_identity(const es::AuthoredGraph& g, const es::GraphNode& n) {
    std::string v = n.type + "|";
    for (const auto& [port, lit] : n.literals) v += port + "=" + std::to_string(lit.bits) + lit.text + ";";
    for (const es::VariableRead& r : g.reads) {
        if (r.node == n.id) v += r.port + "<" + r.variable + ";";
    }
    return v;
}

// Each keyed node's proof keys. Per N1 a wired input's key names only its source form: the upstream nodes
// carry their own keys, so a correct wire from any proven producer matches. KeysMutant::Upstream breaks
// that (the producer's values leak into the consumer's key); NoSrc drops the source-form axis.
std::map<u32, std::vector<std::string>> proof_keys(const es::AuthoredGraph& g, const es::NodeCatalog& cat, KeysMutant mutant) {
    std::map<u32, std::vector<std::string>> keys;
    for (const es::GraphNode& n : g.nodes) {
        const es::NodeTypeInfo* type = cat.find(n.type);
        if (type == nullptr || !keyed_role(type->role)) continue;
        const std::string cls = type->bind_class.empty() ? n.type : type->bind_class;
        std::vector<std::string>& k = keys[n.id];
        if (type->role == es::NodeRole::Bind) k.push_back("node:" + cls + ":" + flow_position(g, n.id) + ":" + delay_form(g, cat, n.id));
        else k.push_back((type->role == es::NodeRole::Operator ? "op:" : "get:") + cls);
        for (const es::CatalogPort& p : es::node_ports(g, cat, n.id)) {
            if (p.output) continue;
            std::string src = "unset", upstream;
            const auto wire = std::find_if(g.data.begin(), g.data.end(), [&](const es::DataLink& l) { return l.to == n.id && l.in_port == p.name; });
            const auto read = std::find_if(g.reads.begin(), g.reads.end(), [&](const es::VariableRead& r) { return r.node == n.id && r.port == p.name; });
            const auto lit = n.literals.find(p.name);
            if (wire != g.data.end()) {
                const es::GraphNode* from = g.node(wire->from);
                const es::NodeTypeInfo* ft = from ? cat.find(from->type) : nullptr;
                src = ft && ft->role == es::NodeRole::GetVariable ? "plain" : ft && ft->role == es::NodeRole::FunctionEntry ? "param" : "expr";
                if (from) upstream = "<" + upstream_identity(g, *from) + ">";
            } else if (read != g.reads.end()) {
                src = read->port.ends_with(".nodeid") ? "varactor" : "var";
            } else if (lit != n.literals.end()) {
                const bool text = p.type_code == 5 || p.type_code == 6;
                const bool empty = text ? lit->second.text.empty() && !lit->second.empty_text : lit->second.bits == 0 && !lit->second.game_none;
                src = empty ? "lit0" : text ? "pool" : "lit";
            }
            // codegen yields after every computed input, whatever the node's own wait (codegen_expr.cpp emit_accessor)
            std::string yld = src == "expr" ? "y" : "n";
            // the source form is src and the yield that follows from it: the mutant drops both
            if (mutant == KeysMutant::NoSrc) src = yld = "*";
            if (mutant == KeysMutant::Upstream) src += upstream;
            k.push_back("in:" + cls + "." + p.name + ":" + std::to_string(p.type_code) + ":" + src + ":" + yld);
        }
    }
    return keys;
}

struct Slice {
    es::AuthoredGraph   g;
    u32                 target{};
    u32                 value{};             // a value node the slice proves through the target it feeds; 0: none
    std::map<u64, u64>  ours_of_stock;   // stock id -> slice id, every rebuilt node
    std::string         context;         // what the slice reproduced: position, delay, wires
    std::string         refusal;
};

// One stock node and its producer closure, rebuilt through the edit functions. Variable hashes and
// starting values are copied as values: a user naming the variable as stock did gets the same ones.
Slice rebuild(const es::AuthoredGraph& stock, const es::NodeCatalog& cat, u32 target) {
    Slice s;
    const auto apply = [&](es::Edit e, const std::string& what) {
        if (!s.refusal.empty()) return false;
        if (!e.graph) {
            s.refusal = what + ": " + e.refusal;
            return false;
        }
        s.g = std::move(*e.graph);
        return true;
    };
    const auto add = [&](std::string_view type, float x) {
        const u32 id = s.g.next_id();
        return apply(es::add_node(s.g, cat, type, x, 0), "add " + std::string(type)) ? id : 0u;
    };
    const auto ensure_variable = [&](const std::string& name) {
        for (const es::GraphVariable& v : s.g.variables) {
            if (v.name == name) return true;
        }
        const auto sv = std::find_if(stock.variables.begin(), stock.variables.end(), [&](const es::GraphVariable& v) { return v.name == name; });
        if (sv == stock.variables.end()) {
            s.refusal = "variable " + name + " is not one of the graph's";
            return false;
        }
        if (!apply(es::add_variable(s.g, name, sv->kind), "add variable " + name)) return false;
        es::GraphVariable& mine = s.g.variables.back();
        mine.hash = sv->hash;
        mine.initial = sv->initial;
        mine.id_key = sv->id_key;
        mine.initial_text = sv->initial_text;
        mine.initial_vector = sv->initial_vector;
        return true;
    };
    std::function<u32(u32)> rebuild_node = [&](u32 stock_id) -> u32 {
        if (const auto it = s.ours_of_stock.find(stock_id); it != s.ours_of_stock.end()) return static_cast<u32>(it->second);
        const es::GraphNode* n = stock.node(stock_id);
        if (n == nullptr || n->type == es::kRawType) {
            if (s.refusal.empty()) s.refusal = "node " + std::to_string(stock_id) + (n ? " is Raw" : " is not in the lifted graph");
            return 0;
        }
        const u32 id = add(n->type, -200.0f * static_cast<float>(s.ours_of_stock.size() + 1));
        if (id == 0) return 0;
        s.ours_of_stock[stock_id] = id;
        if (!n->variable.empty()) {
            if (!ensure_variable(n->variable)) return 0;
            if (!apply(es::set_node_variable(s.g, cat, id, n->variable), "set the node's variable")) return 0;
        }
        for (const auto& [port, lit] : n->literals) {
            if (!apply(es::set_literal(s.g, cat, id, port, lit), "literal " + port)) return 0;
        }
        for (const es::DataLink& l : stock.data) {
            if (l.to != stock_id) continue;
            const u32 from = rebuild_node(l.from);
            if (from == 0 || !apply(es::connect_data(s.g, cat, from, l.out_port, id, l.in_port), "wire into " + l.in_port)) return 0;
            s.context += " wire:" + l.in_port + "<-" + stock.node(l.from)->type;
        }
        for (const es::VariableRead& r : stock.reads) {
            if (r.node != stock_id) continue;
            if (!ensure_variable(r.variable) || !apply(es::connect_variable(s.g, cat, r.variable, id, r.port), "read into " + r.port)) return 0;
            s.context += " read:" + r.port;
        }
        if (n->delayinit && !apply(es::set_delayinit(s.g, cat, id, *n->delayinit), "delayed init")) return 0;
        if (n->delayinit_early) s.context += " early-yield:not-authorable";
        return id;
    };

    // Every stock variable is declared, so the per-node record's variable dump has the same members on both sides.
    for (const es::GraphVariable& v : stock.variables) ensure_variable(v.name);
    const std::string position = flow_position(stock, target);
    u32 parent = 0, parent_exit = 0;
    if (position == "listen") {
        for (const es::ExecLink& l : stock.links) {
            const es::GraphNode* from = stock.node(l.from);
            if (parent != 0 || l.to != target || from == nullptr || from->type != es::kOnEventType) continue;
            parent = add(es::kOnEventType, 0);
            parent_exit = l.exit;
            for (const auto& [port, lit] : from->literals) apply(es::set_literal(s.g, cat, parent, port, lit), "listener literal " + port);
        }
    } else {
        parent = add(es::kOnStartType, 0);
        if (position == "loop") {
            const u32 loop = add(es::kWhileType, 200);
            apply(es::connect_exec(s.g, cat, parent, 0, loop), "On Start -> While");
            parent = loop;
        }
    }
    s.target = rebuild_node(target);
    if (s.target != 0) apply(es::connect_exec(s.g, cat, parent, parent_exit, s.target), "flow into the node");
    if (s.refusal.empty()) s.context = "pos:" + flow_position(s.g, s.target) + " delay:" + delay_form(s.g, cat, s.target) + s.context;
    if (position == "fn") s.refusal = "stock runs it at position " + position + ", which P0 does not rebuild";
    return s;
}

// The slice with one deliberate defect; empty when the case has no site for it.
std::string mutate(Slice& s, const es::NodeCatalog& cat, const std::string& kind) {
    es::Edit e;
    if (kind == "literal" || kind == "value_literal") {
        const u32 site = kind == "literal" ? s.target : s.value;
        const es::GraphNode* at = site == 0 ? nullptr : s.g.node(site);
        if (at == nullptr || at->literals.empty()) return {};
        auto [port, lit] = *at->literals.begin();
        if (lit.type == es::PinType::Text || lit.type == es::PinType::FixedText) lit.text += "x";
        else if (lit.type == es::PinType::Real) lit.bits ^= 0x00400000;   // a mantissa bit: the value moves, stays finite
        else lit.bits ^= 1;
        e = es::set_literal(s.g, cat, site, port, lit);
        if (e.graph) s.g = std::move(*e.graph);
        return e.graph ? (site == s.target ? "literal " : "value node literal ") + port : std::string();
    }
    if (kind == "wire" || kind == "value_wire") {
        const u32 site = kind == "wire" ? s.target : s.value;
        std::string port;
        for (const es::DataLink& l : s.g.data) {
            if (site != 0 && l.to == site) port = l.in_port;
        }
        for (const es::VariableRead& r : s.g.reads) {
            if (site != 0 && port.empty() && r.node == site) port = r.port;
        }
        if (port.empty()) return {};
        e = es::disconnect_port(s.g, site, port);
        if (!e.graph) return {};
        s.g = std::move(*e.graph);
        if (site == s.target) return "wire " + port + " dropped";
        // an engine expression refuses an unset input, so its wire becomes a literal: the code compiles and differs
        for (const es::CatalogPort& p : es::node_ports(s.g, cat, site)) {
            if (p.output || p.name != port) continue;
            e = es::set_literal(s.g, cat, site, port, {p.type, 1, "x", false, false});
            if (e.graph) s.g = std::move(*e.graph);
        }
        return "value node wire " + port + " replaced by a literal";
    }
    if (kind == "delay") {
        const bool waits = es::waits_for_delayinit(s.g, cat, s.target);
        e = es::set_delayinit(s.g, cat, s.target, !waits);
        if (!e.graph || es::waits_for_delayinit(*e.graph, cat, s.target) == waits) return {};
        s.g = std::move(*e.graph);
        return waits ? "delayed-init wait removed" : "delayed-init wait added";
    }
    return {};
}

struct Verdict {
    std::string status, first_difference, applied;
    double      seconds{};
    std::size_t nodes{};
};

Verdict run_case(const echo::script::MsvcToolset& toolset, const es::SchemaTable& schema, const es::NodeCatalog& cat,
                 const fs::path& container, const fs::path& work, const Case& c, const es::StockGraphLift& lift, Slice& s,
                 const std::string& mutant, es::GeneratedModule* judged = nullptr) {
    Verdict v;
    const auto t0 = std::chrono::steady_clock::now();
    std::string base_cpp;
    if (!mutant.empty()) {
        if (auto base = es::recompile_source(s.g, cat, c.asset); base.ok()) base_cpp = std::move(base.value().cpp);
        v.applied = mutate(s, cat, mutant);
        if (v.applied.empty()) {
            v.status = "no site";
            return v;
        }
    }
    auto gen = es::recompile_source(s.g, cat, c.asset);
    if (gen.ok() && !mutant.empty() && gen.value().cpp == base_cpp) {
        // the edit reached the graph but not the code: an equivalent mutant, which no compare can catch
        v.status = "no site";
        v.first_difference = "equivalent: the mutated graph generates byte-identical C++";
        return v;
    }
    if (!gen.ok()) {
        v.status = "refused";
        v.first_difference = gen.diagnostics().front().code + ": " + gen.diagnostics().front().message;
        return v;
    }
    if (judged != nullptr) *judged = gen.value();
    OracleLift subject{lift.lifted, lift.applied, std::move(gen.value().cpp), s.ours_of_stock, {static_cast<u64>(c.node)}};
    const OracleOutcome o = oracle_differential(toolset, schema, c.asset, container, work, subject);
    v.status = o.status;
    v.first_difference = o.first_difference;
    v.nodes = o.nodes_compared;
    v.seconds = seconds_since(t0);
    return v;
}

// A new graph from the slice's node types, built from nothing in the slice's arrangement: other canvas
// positions, every number and text value moved, the same wires and flow. `text_literal` feeds the target's first wired input a literal instead.
es::AuthoredGraph new_graph(const Slice& s, const es::NodeCatalog& cat, bool text_literal, std::string& why, std::string& fed) {
    es::AuthoredGraph g;
    std::map<u32, u32> mine;
    const auto apply = [&](es::Edit e) {
        if (!e.graph) {
            if (why.empty()) why = e.refusal;
            return;
        }
        g = std::move(*e.graph);
    };
    // the user's own variables: other names (so other hashes) of the same kinds
    const auto renamed = [](const std::string& name) { return "new_" + name; };
    for (const es::GraphVariable& v : s.g.variables) apply(es::add_variable(g, renamed(v.name), v.kind));
    for (const es::GraphNode& n : s.g.nodes) {
        mine[n.id] = g.next_id();
        apply(es::add_node(g, cat, n.type, n.x + 33, n.y + 77));
        if (!n.variable.empty()) apply(es::set_node_variable(g, cat, mine[n.id], renamed(n.variable)));
        for (auto [port, lit] : n.literals) {
            if (lit.type == es::PinType::Text || lit.type == es::PinType::FixedText) lit.text = "NEW " + lit.text;
            else if (lit.type == es::PinType::Int || lit.type == es::PinType::Real) lit.bits += 3;
            apply(es::set_literal(g, cat, mine[n.id], port, lit));
        }
        if (n.delayinit) apply(es::set_delayinit(g, cat, mine[n.id], *n.delayinit));
    }
    for (const es::DataLink& l : s.g.data) {
        if (text_literal && l.to == s.target && fed.empty()) {
            fed = l.in_port;
            es::PinType type = es::PinType::Text;
            for (const es::CatalogPort& p : es::node_ports(g, cat, mine[l.to])) {
                if (p.name == l.in_port) type = p.type;
            }
            apply(es::set_literal(g, cat, mine[l.to], l.in_port, {type, 0, "HELLO", false}));
            continue;
        }
        apply(es::connect_data(g, cat, mine[l.from], l.out_port, mine[l.to], l.in_port));
    }
    for (const es::VariableRead& r : s.g.reads) apply(es::connect_variable(g, cat, renamed(r.variable), mine[r.node], r.port));
    for (const es::ExecLink& l : s.g.links) apply(es::connect_exec(g, cat, mine[l.from], l.exit, mine[l.to]));
    return g;
}

}  // namespace

int run_node_spec(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --node-spec <corpus> <catalog> <exit_pins> <work> --case <asset>:<node>[:<label>] ... "
                    "[--mutate literal|wire|delay] [--keys-mutate no-src|upstream] [--new-from <label>] [--out <tsv>]\n");
        return 2;
    }
    const fs::path corpus = argv[2], catalog_dir = argv[3], exit_pins = argv[4], work = argv[5];
    std::vector<Case> cases;
    std::string mutant, new_from;
    KeysMutant keys_mutant = KeysMutant::None;
    fs::path out_tsv;
    double max_seconds = 0;   // 0: times are reported, not judged (a case's time includes cl.exe, which load slows)
    for (int i = 6; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--case" && i + 1 < argc) {
            const std::string spec = argv[++i];
            Case c;
            const std::size_t colon = spec.find(':'), second = spec.find(':', colon + 1);
            c.asset = std::stoull(spec.substr(0, colon), nullptr, 16);
            c.node = static_cast<u32>(std::stoul(spec.substr(colon + 1, second - colon - 1)));
            c.label = second == std::string::npos ? std::to_string(c.node) : spec.substr(second + 1);
            cases.push_back(c);
        } else if (a == "--mutate" && i + 1 < argc) {
            mutant = argv[++i];
        } else if (a == "--keys-mutate" && i + 1 < argc) {
            const std::string k = argv[++i];
            keys_mutant = k == "no-src" ? KeysMutant::NoSrc : k == "upstream" ? KeysMutant::Upstream : KeysMutant::None;
            if (keys_mutant == KeysMutant::None) return std::printf("FAIL unknown --keys-mutate %s\n", k.c_str()), 2;
        } else if (a == "--new-from" && i + 1 < argc) {
            new_from = argv[++i];
        } else if (a == "--max-seconds" && i + 1 < argc) {
            max_seconds = std::stod(argv[++i]);
        } else if (a == "--out" && i + 1 < argc) {
            out_tsv = argv[++i];
        } else {
            return std::printf("FAIL unknown argument %s\n", a.c_str()), 2;
        }
    }
    if (!mutant.empty() && mutant != "literal" && mutant != "wire" && mutant != "delay") return std::printf("FAIL unknown --mutate %s\n", mutant.c_str()), 2;
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) return std::printf("FAIL %s\n", toolset.diagnostics().front().message.c_str()), 1;
    const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins);
    if (!catalog.ok()) return std::printf("FAIL the node catalogue does not load: %s\n", catalog.diagnostics().front().message.c_str()), 1;
    const es::SchemaTable schema = load_harness_schema(catalog_dir);
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    fs::create_directories(work);

    std::ofstream tsv;
    if (!out_tsv.empty()) {
        tsv.open(out_tsv, std::ios::binary);
        tsv << "label\tasset\tnode\ttype\tcontext\tmutant\tverdict\tseconds\tnodes\tfirst_difference\n";
    }
    int failures = 0, caught = 0, survived = 0;
    std::set<std::string> proven;
    std::map<std::string, Slice> passed;
    for (const Case& c : cases) {
        const auto container = containers.find(c.asset);
        if (container == containers.end()) {
            std::printf("FAIL %s: asset %s is not in the corpus\n", c.label.c_str(), hex16(c.asset).c_str());
            ++failures;
            continue;
        }
        const es::StockGraphLift lift = es::lift_stock_graph(read_bytes(container->second), c.asset, catalog.value(), true);
        const auto stock = es::parse_graph(lift.graph);
        if (!lift.flow_applied || !stock.ok()) {
            std::printf("FAIL %s: no whole lift of %s: %s\n", c.label.c_str(), hex16(c.asset).c_str(), one_line(lift.reason, 200).c_str());
            ++failures;
            continue;
        }
        const es::GraphNode* target = stock.value().node(c.node);
        Slice s = rebuild(stock.value(), catalog.value(), c.node);
        if (target == nullptr || !s.refusal.empty()) {
            std::printf("FAIL %s: the slice is not buildable through the edit functions: %s\n", c.label.c_str(),
                        target ? s.refusal.c_str() : "no such node");
            ++failures;
            continue;
        }
        const Verdict v = run_case(toolset.value(), schema, catalog.value(), container->second, work / c.label, c, lift, s, mutant);
        const bool pass = v.status == "equal";
        const char* outcome = mutant.empty() ? (pass ? "PASS" : "FAIL") : v.status == "no site" ? "NO-SITE" : pass ? "SURVIVED" : "CAUGHT";
        std::printf("%s %s %s:%u %s [%s]%s%s %.1f s, %zu record(s)\n", outcome,
                    c.label.c_str(), hex16(c.asset).c_str(), c.node, target->type.c_str(), s.context.c_str(),
                    v.applied.empty() ? "" : (" mutant: " + v.applied).c_str(), pass ? "" : (" -> " + v.status).c_str(), v.seconds, v.nodes);
        if (!pass && !v.first_difference.empty()) std::printf("  %s\n", one_line(v.first_difference, 600).c_str());
        if (tsv) {
            tsv << c.label << '\t' << hex16(c.asset) << '\t' << c.node << '\t' << target->type << '\t' << s.context << '\t'
                << (v.applied.empty() ? mutant : v.applied) << '\t' << v.status << '\t' << v.seconds << '\t' << v.nodes << '\t'
                << one_line(v.first_difference, 300) << '\n';
        }
        if (mutant.empty()) {
            if (!pass) ++failures;
            if (pass && max_seconds > 0 && v.seconds > max_seconds) {
                std::printf("FAIL %s: %.1f s, over the %.0f s a slice may take\n", c.label.c_str(), v.seconds, max_seconds);
                ++failures;
            }
            if (pass) {
                for (const auto& [node, keys] : proof_keys(s.g, catalog.value(), keys_mutant)) proven.insert(keys.begin(), keys.end());
                passed.emplace(c.label, std::move(s));
            }
        } else if (v.status == "no site") {
            std::printf("  (no %s site in this case%s)\n", mutant.c_str(), v.first_difference.empty() ? "" : (": " + v.first_difference).c_str());
        } else {
            ++(pass ? survived : caught);
        }
    }
    if (!mutant.empty()) {
        std::printf("NODE-SPEC MUTANT %s: %d caught, %d survived\n", mutant.c_str(), caught, survived);
        return caught > 0 && survived == 0 && failures == 0 ? 0 : 1;
    }

    if (!new_from.empty()) {
        const auto source = passed.find(new_from);
        if (source == passed.end()) {
            std::printf("FAIL new graphs: case %s did not pass, so nothing proves its keys\n", new_from.c_str());
            ++failures;
        } else {
            for (const bool literal_fed : {false, true}) {
                std::string why, fed;
                const es::AuthoredGraph g = new_graph(source->second, catalog.value(), literal_fed, why, fed);
                const char* name = literal_fed ? "new_literal" : "new_wired";
                if (!why.empty() || (literal_fed && fed.empty())) {
                    std::printf("FAIL %s: not buildable through the edit functions: %s\n", name, why.empty() ? "no wired input to feed" : why.c_str());
                    ++failures;
                    continue;
                }
                const auto t0 = std::chrono::steady_clock::now();
                auto gen = es::recompile_source(g, catalog.value(), 0x53335030u);
                if (!gen.ok()) {
                    std::printf("FAIL %s: codegen refused it: %s\n", name,
                                one_line(gen.diagnostics().front().code + " " + gen.diagnostics().front().message, 300).c_str());
                    ++failures;
                    continue;
                }
                const auto key = echo::keys::map_scoped("s3p0", name);
                const auto built = es::build_script_dll(toolset.value(), gen.value().cpp, key.value(), work / name);
                if (!built.ok()) {
                    std::printf("FAIL %s does not compile: %s\n", name,
                                one_line(built.diagnostics().front().code + " " + built.diagnostics().front().message, 300).c_str());
                    ++failures;
                    continue;
                }
                std::vector<std::string> gaps;
                std::size_t features = 0;
                for (const auto& [node, keys] : proof_keys(g, catalog.value(), keys_mutant)) {
                    features += keys.size();
                    for (const std::string& k : keys) {
                        if (!proven.count(k)) gaps.push_back(std::to_string(node) + " " + k);
                    }
                }
                std::printf("%s compiled (%zu bytes of C++, %.1f s); %zu keys, tier %s\n", name, gen.value().cpp.size(), seconds_since(t0),
                            features, gaps.empty() ? "proven-parts" : "unchecked");
                for (const std::string& gap : gaps) std::printf("  unchecked: %s why=no_proof\n", gap.c_str());
                if (!literal_fed && !gaps.empty()) {
                    std::printf("FAIL a correct wired input from a proven producer must be proven: %s\n", gaps.front().c_str());
                    ++failures;
                }
                const bool fed_gap = std::any_of(gaps.begin(), gaps.end(), [&](const std::string& k) { return k.find("." + fed + ":") != std::string::npos; });
                if (literal_fed && !fed_gap) {
                    std::printf("FAIL the literal-fed %s placement no slice proved must be unchecked\n", fed.c_str());
                    ++failures;
                }
            }
        }
    }
    std::printf("NODE-SPEC %s: %zu case(s), %d failure(s), %zu proven key(s)\n", failures ? "FAIL" : "PASS", cases.size(), failures, proven.size());
    return failures ? 1 : 0;
}

// mod_load --f9-families <corpus> <catalog> <exit_pins> <work> <f9_families.tsv> [--ledger-in TSV] [--ledger-out TSV]
//          [--out TSV] [--type T]... [--only <asset>]... [--max-per-form N] [--max-per-type N] [--expect-pass]
//          [--mutate literal|wire|delay] [--mutant tier_without_source]
// (S3 P7.) Every stock placement of an F9 family type is read from the scripts that lift; per distinct form (its
// keys by node_spec's derivation) not yet proven, up to --max-per-form placements are sliced. A slice equal to stock
// proves the recorder's keys of the code it judged: the target's own and those of the operators and expressions
// feeding it, never an exit row (a slice's routing is scaffold). The SC3 table then gives each family type its tier
// before and after, its proven forms and, per missing key prefix, why it stays unproven.
namespace {

struct F9Type { std::string family, type; };

bool read_f9_families(const fs::path& tsv, std::vector<F9Type>& out, std::string& why) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) return why = "cannot read " + tsv.string(), false;
    bool header = true;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::size_t a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) return why = "a row needs family, type and why: " + line, false;
        if (std::exchange(header, false)) continue;
        const std::string reason = line.substr(b + 1);
        if (reason.starts_with("refused:") || reason.starts_with("engine_read:")) continue;
        out.push_back({line.substr(0, a), line.substr(a + 1, b - a - 1)});
    }
    if (out.empty()) why = "no placeable rows in " + tsv.string();
    return !out.empty();
}

struct Placement {
    u64                      asset{};
    u32                      node{};
    u32                      consumer{};   // a value node's first downstream node that runs: its slice target
    std::vector<std::string> keys;   // node_spec's derivation on the stock graph: selects slices, proves nothing
    bool                     whole{};
    std::size_t              raws{};
    std::string              lift_reason;
};

// Lower is closer to verifying: a whole lift carrying few Raw nodes, then a lift that did not apply its flow.
// The edit API's rule (graph_commands is_value_node): no execution input, so no slice can flow into it.
bool value_node(const es::NodeTypeInfo& t) {
    return t.is_expression || t.role == es::NodeRole::Operator || t.role == es::NodeRole::GetVariable;
}

// Breadth-first along the data links out of `value`: the nearest node that is not itself a value node. Its
// accessors pull the value node's output, so its per-node record judges the value node's fill code too.
u32 first_runner_fed_by(const es::AuthoredGraph& g, const es::NodeCatalog& cat, u32 value) {
    std::vector<u32> frontier{value};
    std::set<u32> seen{value};
    for (std::size_t i = 0; i < frontier.size(); ++i) {
        for (const es::DataLink& l : g.data) {
            if (l.from != frontier[i] || !seen.insert(l.to).second) continue;
            const es::GraphNode* n = g.node(l.to);
            const es::NodeTypeInfo* t = n != nullptr && n->type != es::kRawType ? cat.find(n->type) : nullptr;
            if (t == nullptr) continue;
            if (!value_node(*t)) return l.to;
            frontier.push_back(l.to);
        }
    }
    return 0;
}

std::pair<int, std::size_t> distance_to_verifying(const Placement& p) { return {p.whole ? 0 : 1, p.raws}; }

bool key_has_prefix(const std::string& key, const std::string& prefix) { return (key + ":").starts_with(prefix); }

struct F9Row {
    F9Type                                           t;
    const es::NodeTypeInfo*                          info{};
    es::Proof                                        before{es::Proof::Unchecked}, after{es::Proof::Unchecked};
    std::vector<Placement>                           placements;
    std::size_t                                      sliced{}, passed{};
    std::vector<std::string>                         failures;   // "asset:node -> first difference"
    std::vector<std::pair<std::string, std::string>> missing;    // key prefix -> why it stays unproven
};

std::string closest_hint(const std::vector<const Placement*>& uses) {
    const Placement* best = nullptr;
    for (const Placement* p : uses) {
        if (best == nullptr || distance_to_verifying(*p) < distance_to_verifying(*best)) best = p;
    }
    if (best == nullptr) return {};
    return "; closest stock script " + hex16(best->asset) +
           (best->whole ? " (lifts whole, " + std::to_string(best->raws) + " Raw node(s) left)" : " (" + one_line(best->lift_reason, 120) + ")");
}

std::string why_unproven(const std::string& prefix, const F9Row& r, bool census_given) {
    if (prefix.starts_with("exit:")) {
        if (!census_given) return "exit rows are proven only by the census, and no census ledger was given (--ledger-in)";
        std::vector<const Placement*> uses;
        for (const Placement& p : r.placements) uses.push_back(&p);
        if (uses.empty()) return "no stock placement in a script that lifts";
        return "exit rows are proven only by the census and no census-equivalent script routes this exit (" + std::to_string(uses.size()) +
               " stock placement(s))" + closest_hint(uses);
    }
    std::vector<const Placement*> uses, blocked;
    for (const Placement& p : r.placements) {
        if (!std::any_of(p.keys.begin(), p.keys.end(), [&](const std::string& k) { return key_has_prefix(k, prefix); })) continue;
        uses.push_back(&p);
        if (!p.whole) blocked.push_back(&p);
    }
    if (r.info->role != es::NodeRole::Bind && uses.empty()) {
        return "a " + std::string(r.info->role == es::NodeRole::Expression ? "expression" : r.info->role == es::NodeRole::Operator ? "operator" : "flow intrinsic") +
               " is proven by the census or by the slice of a node it feeds; no census-equivalent script and no slice exercised it";
    }
    if (uses.empty()) return "no stock placement in a script that lifts fills it";
    if (blocked.size() == uses.size()) {
        return "stock fills it only in scripts that do not lift whole (" + std::to_string(uses.size()) + ")" + closest_hint(blocked);
    }
    for (const std::string& f : r.failures) return "the slices of its whole-lifted placements did not prove it: " + one_line(f, 200);
    return "its whole-lifted placements were not sliced (over --max-per-type) or their slices proved other forms" + closest_hint(blocked);
}

// SC3: every family type the table calls proven has, for each prefix of its complete form, a key whose ledger
// sources name a proof source (census, class spec or slice); a play note or an empty source list proves nothing.
int sc3_check(const std::vector<F9Row>& rows, const es::ProofLedger& ledger) {
    int failures = 0;
    for (const F9Row& r : rows) {
        if (r.after != es::Proof::Proven) continue;
        for (const std::string& prefix : es::complete_form_prefixes(*r.info)) {
            bool sourced = false;
            for (std::string_view k : ledger.keys_of_form(prefix)) {
                for (const std::string& s : ledger.sources(k)) {
                    sourced |= s.starts_with("census:") || s == "classspec" || s.starts_with("slice:");
                }
            }
            if (!sourced) {
                std::printf("FAIL SC3 %s/%s is marked proven but no key of %s has a ledger source\n", r.t.family.c_str(), r.t.type.c_str(),
                            prefix.c_str());
                ++failures;
            }
        }
    }
    return failures;
}

using LedgerSources = std::map<std::string, std::vector<std::string>, std::less<>>;

}  // namespace

int run_f9_families(int argc, char** argv) {
    if (argc < 7) {
        std::printf("usage: mod_load --f9-families <corpus> <catalog> <exit_pins> <work> <f9_families.tsv> [--ledger-in TSV] "
                    "[--ledger-out TSV] [--out TSV] [--type T]... [--only <asset>]... [--max-per-form N] [--max-per-type N] "
                    "[--expect-pass] [--mutate literal|value_literal|wire|value_wire|delay] [--mutant tier_without_source]\n");
        return 64;
    }
    const fs::path corpus = argv[2], catalog_dir = argv[3], exit_pins = argv[4], work = argv[5], families_tsv = argv[6];
    fs::path ledger_in, ledger_out, out_tsv;
    std::set<std::string> only_types;
    std::set<u64> only_assets;
    std::size_t max_per_form = 2, max_per_type = 12;
    bool expect_pass = false, plant_unsourced = false;
    std::string mutant;
    for (int i = 7; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--expect-pass") expect_pass = true;
        else if (a == "--ledger-in" && has_value) ledger_in = argv[++i];
        else if (a == "--ledger-out" && has_value) ledger_out = argv[++i];
        else if (a == "--out" && has_value) out_tsv = argv[++i];
        else if (a == "--type" && has_value) only_types.insert(argv[++i]);
        else if (a == "--only" && has_value) only_assets.insert(std::strtoull(argv[++i], nullptr, 16));
        else if (a == "--max-per-form" && has_value) max_per_form = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--max-per-type" && has_value) max_per_type = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--mutate" && has_value) mutant = argv[++i];
        else if (a == "--mutant" && has_value && std::string(argv[i + 1]) == "tier_without_source") plant_unsourced = (++i, true);
        else return std::printf("FAIL unknown argument %s\n", a.c_str()), 64;
    }
    if (!mutant.empty() && mutant != "literal" && mutant != "value_literal" && mutant != "wire" && mutant != "value_wire" && mutant != "delay") return std::printf("FAIL unknown --mutate %s\n", mutant.c_str()), 64;

    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) return std::printf("FAIL %s\n", toolset.diagnostics().front().message.c_str()), 1;
    const auto catalog = es::NodeCatalog::load(catalog_dir, exit_pins);
    if (!catalog.ok()) return std::printf("FAIL the node catalogue does not load: %s\n", catalog.diagnostics().front().message.c_str()), 1;
    const es::NodeCatalog& cat = catalog.value();
    const es::SchemaTable schema = load_harness_schema(catalog_dir);
    std::vector<F9Type> families;
    if (std::string why; !read_f9_families(families_tsv, families, why)) return std::printf("FAIL %s\n", why.c_str()), 1;

    const std::string digest = es::proof_catalog_digest(catalog_dir, exit_pins);
    const es::LedgerStamp stamp{std::string(es::codegen_fingerprint()), kOracleFingerprint, digest,
                                es::proof_corpus_digest(corpus / "StreamingScriptWin10")};
    LedgerSources sources;
    es::ProofLedger before = es::ProofLedger::none();
    if (!ledger_in.empty()) {
        auto loaded = es::ProofLedger::load(ledger_in, stamp);
        if (!loaded.has_value() || loaded.value().stale()) {
            return std::printf("FAIL the ledger %s does not load fresh for this build, catalogue and corpus\n", ledger_in.string().c_str()), 1;
        }
        before = std::move(loaded.value());
        for (std::string_view key : before.keys_with_prefix("")) {
            const auto src = before.sources(key);
            sources.emplace(std::string(key), std::vector<std::string>(src.begin(), src.end()));
        }
    }

    std::vector<F9Row> rows;
    std::map<std::string, std::size_t> row_of_type;
    for (const F9Type& f : families) {
        if (!only_types.empty() && !only_types.contains(f.type)) continue;
        const es::NodeTypeInfo* info = cat.find(f.type);
        if (info == nullptr) return std::printf("FAIL %s/%s is not in the catalogue\n", f.family.c_str(), f.type.c_str()), 1;
        row_of_type.emplace(f.type, rows.size());
        rows.push_back({f, info, es::node_type_proof(*info, before)});
    }
    if (rows.empty()) return std::printf("FAIL no family type matches --type\n"), 1;

    // Every placement of a family type, from each script whose lift parses.
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");
    std::size_t scanned = 0, unparsed = 0;
    for (const auto& [asset, path] : containers) {
        if (!only_assets.empty() && !only_assets.contains(asset)) continue;
        ++scanned;
        const es::StockGraphLift lift = es::lift_stock_graph(read_bytes(path), asset, cat, true);
        const auto stock = es::parse_graph(lift.graph);
        if (lift.graph.empty() || !stock.ok()) {
            ++unparsed;
            continue;
        }
        const es::AuthoredGraph& g = stock.value();
        const std::size_t raws = static_cast<std::size_t>(std::count_if(g.nodes.begin(), g.nodes.end(), [](const es::GraphNode& n) { return n.type == es::kRawType; }));
        const auto keys = proof_keys(g, cat, KeysMutant::None);
        for (const es::GraphNode& n : g.nodes) {
            const auto row = row_of_type.find(n.type);
            if (row == row_of_type.end()) continue;
            const auto k = keys.find(n.id);
            const u32 consumer = value_node(*rows[row->second].info) ? first_runner_fed_by(g, cat, n.id) : 0;
            rows[row->second].placements.push_back({asset, n.id, consumer, k == keys.end() ? std::vector<std::string>{} : k->second,
                                                    lift.flow_applied, raws, lift.flow_applied ? std::string() : lift.reason});
        }
    }
    std::printf("F9-FAMILIES scanned %zu script(s), %zu without a parsable lift\n", scanned, unparsed);

    // Per type and distinct form with a key the ledger lacks, up to max_per_form whole-lifted placements.
    // A value node has no execution input: its slice targets the node it feeds, whose closure rebuilds it.
    struct SliceCase { std::size_t row; const Placement* p; u32 target; };
    std::vector<SliceCase> cases;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const bool value = value_node(*rows[r].info);
        if (rows[r].info->role != es::NodeRole::Bind && !value) continue;
        std::map<std::string, std::vector<const Placement*>> forms;
        for (const Placement& p : rows[r].placements) {
            if (!p.whole || (value && p.consumer == 0)) continue;
            std::string form;
            for (const std::string& k : p.keys) form += k + " ";
            forms[form].push_back(&p);
        }
        std::size_t taken = 0;
        for (const auto& [form, ps] : forms) {
            const bool known = std::all_of(ps.front()->keys.begin(), ps.front()->keys.end(), [&](const std::string& k) { return before.proven(k); });
            if (known) continue;
            std::set<u64> assets;
            for (const Placement* p : ps) {
                if (taken >= max_per_type || assets.size() >= max_per_form) break;
                if (!assets.insert(p->asset).second) continue;
                cases.push_back({r, p, value ? p->consumer : p->node});
                ++taken;
            }
        }
    }
    std::sort(cases.begin(), cases.end(), [](const SliceCase& a, const SliceCase& b) { return std::tie(a.p->asset, a.target, a.p->node) < std::tie(b.p->asset, b.target, b.p->node); });
    std::printf("F9-FAMILIES %zu slice case(s) selected\n", cases.size());

    fs::create_directories(work);
    int failures = 0;
    std::size_t added = 0, passed_total = 0;
    std::optional<std::pair<u64, es::StockGraphLift>> lift;
    for (const SliceCase& sc : cases) {
        F9Row& row = rows[sc.row];
        const Placement& p = *sc.p;
        const std::string label = row.t.type + "_" + hex16(p.asset) + "_" + std::to_string(p.node) +
                                  (sc.target != p.node ? "_via_" + std::to_string(sc.target) : std::string());
        if (!lift || lift->first != p.asset) lift.emplace(p.asset, es::lift_stock_graph(read_bytes(containers.at(p.asset)), p.asset, cat, true));
        const auto stock = es::parse_graph(lift->second.graph);
        if (!stock.ok()) return std::printf("FAIL %s no longer parses\n", hex16(p.asset).c_str()), 1;
        Slice s = rebuild(stock.value(), cat, sc.target);
        if (sc.target != p.node && s.refusal.empty()) s.value = static_cast<u32>(s.ours_of_stock.at(p.node));
        ++row.sliced;
        if (!s.refusal.empty()) {
            row.failures.push_back(hex16(p.asset) + ":" + std::to_string(p.node) + " -> not buildable through the edit functions: " + s.refusal);
            std::printf("SLICE-REFUSED %s: %s\n", label.c_str(), s.refusal.c_str());
            if (expect_pass) ++failures;
            continue;
        }
        es::GeneratedModule judged;
        const Case c{p.asset, sc.target, label};
        const Verdict v = run_case(toolset.value(), schema, cat, containers.at(p.asset), work / label, c, lift->second, s, mutant, &judged);
        const bool pass = v.status == "equal";
        if (!pass) {
            row.failures.push_back(hex16(p.asset) + ":" + std::to_string(p.node) + " -> " + v.status + ": " + v.first_difference);
            std::printf("SLICE-%s %s [%s] -> %s %s\n", v.status == "no site" ? "NO-SITE" : "DIFFERS", label.c_str(), s.context.c_str(),
                        v.status.c_str(), one_line(v.first_difference, 300).c_str());
            if (expect_pass && v.status != "no site") {
                std::printf("FAIL slice %s does not match stock\n", label.c_str());
                ++failures;
            }
            continue;
        }
        if (!mutant.empty()) {
            std::printf("FAIL slice %s matched stock under the %s mutant\n", label.c_str(), mutant.c_str());
            ++failures;
            continue;
        }
        ++row.passed;
        ++passed_total;
        const std::string source = "slice:" + hex16(p.asset) + ":" + std::to_string(p.node);
        std::size_t proved = 0;
        for (const es::FeatureUse& f : judged.features) {
            const es::GraphNode* n = s.g.node(f.node);
            const es::NodeTypeInfo* t = n ? cat.find(n->type) : nullptr;
            const bool judged_code = f.node == s.target || (t && (t->role == es::NodeRole::Operator || t->role == es::NodeRole::Expression));
            const std::string& key = judged.feature_keys[f.key];
            if (!judged_code || key.starts_with("exit:")) continue;
            std::vector<std::string>& src = sources[key];
            if (std::find(src.begin(), src.end(), source) != src.end()) continue;
            added += src.empty();
            src.push_back(source);
            ++proved;
        }
        std::printf("SLICE-PASS %s [%s] %.1f s, %zu key source(s)\n", label.c_str(), s.context.c_str(), v.seconds, proved);
    }

    // The merged ledger, written with the census's header and loaded back the editor's way.
    es::ProofLedger after = es::ProofLedger::none();
    {
        const std::string text = es::ProofLedger::text(stamp, sources);
        if (!ledger_out.empty()) {
            std::error_code ec;
            fs::create_directories(ledger_out.parent_path(), ec);
            std::ofstream o(ledger_out, std::ios::binary | std::ios::trunc);
            o << text;
        }
        auto loaded = es::ProofLedger::parse(text, stamp);
        if (!loaded.has_value() || loaded.value().stale()) return std::printf("FAIL the merged ledger does not load back fresh\n"), 1;
        after = std::move(loaded.value());
    }

    std::size_t family_before = 0, family_after = 0;
    for (F9Row& r : rows) {
        r.after = es::node_type_proof(*r.info, after);
        family_before += r.before == es::Proof::Proven;
        family_after += r.after == es::Proof::Proven;
        if (r.after == es::Proof::Proven) continue;
        for (const std::string& prefix : es::complete_form_prefixes(*r.info)) {
            if (after.keys_of_form(prefix).empty()) r.missing.emplace_back(prefix, why_unproven(prefix, r, !ledger_in.empty()));
        }
    }
    if (plant_unsourced) {
        const auto site = std::find_if(rows.begin(), rows.end(), [](const F9Row& r) { return r.after != es::Proof::Proven; });
        if (site == rows.end()) return std::printf("F9-FAMILIES mutant tier_without_source: no site, every family type is proven\n"), 1;
        site->after = es::Proof::Proven;
        std::printf("F9-FAMILIES mutant tier_without_source: %s marked proven\n", site->t.type.c_str());
    }

    std::size_t types_before = 0, types_after = 0, available = 0;
    for (const es::NodeTypeInfo& t : cat.entries()) {
        const es::Proof b = es::node_type_proof(t, before), a = es::node_type_proof(t, after);
        available += a != es::Proof::Unavailable;
        types_before += b == es::Proof::Proven;
        types_after += a == es::Proof::Proven;
    }

    std::ofstream tsv;
    if (!out_tsv.empty()) {
        tsv.open(out_tsv, std::ios::binary);
        tsv << "family\ttype\tbefore\tafter\tplacements\tsliced\tpassed\tproven_forms\tmissing\n";
    }
    for (const F9Row& r : rows) {
        std::string forms, missing;
        for (const std::string& f : es::proven_forms(*r.info, after)) forms += (forms.empty() ? "" : "; ") + f;
        for (const auto& [prefix, why] : r.missing) missing += (missing.empty() ? "" : " | ") + prefix + " " + why;
        std::printf("F9 %s/%s %s -> %s, %zu placement(s), %zu sliced, %zu passed\n", r.t.family.c_str(), r.t.type.c_str(),
                    std::string(es::proof_name(r.before)).c_str(), std::string(es::proof_name(r.after)).c_str(), r.placements.size(), r.sliced, r.passed);
        if (!forms.empty()) std::printf("  proven forms: %s\n", forms.c_str());
        for (const auto& [prefix, why] : r.missing) std::printf("  unproven %s: %s\n", prefix.c_str(), why.c_str());
        if (tsv) {
            tsv << r.t.family << '\t' << r.t.type << '\t' << es::proof_name(r.before) << '\t' << es::proof_name(r.after) << '\t' << r.placements.size()
                << '\t' << r.sliced << '\t' << r.passed << '\t' << forms << '\t' << missing << '\n';
        }
    }
    failures += sc3_check(rows, after);
    if (mutant.empty() && passed_total == 0 && !cases.empty()) {
        std::printf("FAIL no slice matched stock, so nothing was proven\n");
        ++failures;
    }
    std::printf("F9-FAMILIES %s: family types proven %zu -> %zu of %zu; node types with a complete proven form %zu -> %zu of %zu; "
                "%zu slice(s) passed of %zu; %zu key(s) new, ledger %zu keys\n",
                failures ? "FAIL" : "PASS", family_before, family_after, rows.size(), types_before, types_after, available, passed_total,
                cases.size(), added, sources.size());
    return failures ? 1 : 0;
}
