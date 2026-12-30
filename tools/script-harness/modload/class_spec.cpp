// `mod_load --class-spec`: C4, the class spec, and the execution-class sweep it runs on. Every placeable game
// class (execution node or engine expression) is authored into a graph through the edit API, batched several to
// a DLL, built with the export toolchain and host-checked in a child process as an export is (I8). The module's
// setup_bindings then runs here against recording registries: each class's Bind must declare the (port, type
// code) multiset the game's own compiled Bind declares (bindscan's DLL_BIND_PORTS.tsv), and an expression's
// emitted Get must answer every key the shipped Get dispatches on. Only a passing class's node:, get: and getin:
// keys, as the recorder wrote them, become proven, with source `classspec`. Fill code, exits and delay are not
// proven here: they stay with the census and node slices.

#include "harness.hpp"
#include "../../script-check/host_load.hpp"

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/host_check.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace es = echo::script;
namespace fs = std::filesystem;
using echo::u32;
using echo::u64;

namespace {

using PortSet = std::multiset<std::pair<std::string, int>>;

std::vector<std::vector<std::string>> tsv_rows(const fs::path& p) {
    std::vector<std::vector<std::string>> out;
    std::ifstream in(p, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.starts_with("#")) continue;
        std::vector<std::string> cells;
        std::stringstream ss(line);
        for (std::string cell; std::getline(ss, cell, '\t');) cells.push_back(cell);
        out.push_back(std::move(cells));
    }
    return out;
}

struct ShippedBind {
    u64         typehash{};
    std::string asset = "-";   // the stock container bindscan read this Bind from, when its table says
    PortSet     ports;
};

std::map<std::string, ShippedBind> shipped_binds(const fs::path& dir) {
    std::map<std::string, ShippedBind> out;
    for (const auto& r : tsv_rows(dir / "DLL_BIND_TYPES.tsv")) {
        if (r.size() < 2 || r[0] == "class") continue;
        ShippedBind& b = out[r[0]];
        b.typehash = std::strtoull(r[1].c_str(), nullptr, 16);
        if (r.size() >= 5 && !r[4].empty()) b.asset = r[4];
    }
    for (const auto& r : tsv_rows(dir / "DLL_BIND_PORTS.tsv")) {
        if (r.size() < 3 || r[0] == "class") continue;
        if (const auto it = out.find(r[0]); it != out.end()) it->second.ports.insert({r[1], std::atoi(r[2].c_str())});
    }
    return out;
}

std::string first_message(std::span<const echo::Diagnostic> d) {
    return d.empty() ? std::string("(no diagnostic)") : d.front().code + ": " + d.front().message;
}

std::optional<es::VarKind> kind_for(es::PinType t) {
    for (const es::VarKind k : {es::VarKind::Int, es::VarKind::Real, es::VarKind::Bool, es::VarKind::Symbol,
                                es::VarKind::Actor, es::VarKind::String}) {
        if (es::pin_type_accepts(t, k)) return k;
    }
    return std::nullopt;
}

std::string port_list(const PortSet& ports) {
    std::string out;
    for (const auto& [port, code] : ports) out += (out.empty() ? "" : " ") + port + "/" + std::to_string(code);
    return out.empty() ? "(none)" : out;
}

// On Start, then every execution class in one exec chain, every expression output into a Set Variable on the
// same chain. Inputs get a neutral literal where the edit API takes one, else a variable read of their type.
std::optional<es::AuthoredGraph> spec_graph(const es::NodeCatalog& cat, const std::vector<const es::NodeTypeInfo*>& classes,
                                            std::map<std::string, u32>& node_of, std::string& why) {
    es::AuthoredGraph g;
    const auto apply = [&](es::Edit e) {
        if (!e.graph) {
            why = e.refusal;
            return false;
        }
        g = std::move(*e.graph);
        return true;
    };
    if (!apply(es::add_node(g, cat, es::kOnStartType, 0, 0))) return std::nullopt;
    u32 last = g.nodes.back().id;
    for (const es::NodeTypeInfo* t : classes) {
        if (!apply(es::add_node(g, cat, t->name, 0, 200))) {
            why = t->name + ": " + why;
            return std::nullopt;
        }
        const u32 id = g.nodes.back().id;
        node_of[t->name] = id;
        for (const es::CatalogPort& p : t->ports) {
            if (!p.output) {
                const es::Literal neutral = neutral_literal(p.type);
                if (holds_literal(g, id, p.name, neutral)) continue;
                if (auto e = es::set_literal(g, cat, id, p.name, neutral); e.graph) {
                    g = std::move(*e.graph);
                } else if (const auto kind = kind_for(p.type)) {
                    const std::string var = "in" + std::to_string(id) + "_" + std::to_string(g.variables.size());
                    if (!apply(es::add_variable(g, var, *kind)) || !apply(es::connect_variable(g, cat, var, id, p.name))) return std::nullopt;
                }
                continue;
            }
            if (!t->is_expression) continue;
            const auto kind = kind_for(p.type);
            if (!kind) continue;
            const std::string var = "v" + std::to_string(id) + "_" + std::to_string(g.variables.size());
            if (!apply(es::add_variable(g, var, *kind)) || !apply(es::add_node(g, cat, es::kSetVariableType, 0, 0))) return std::nullopt;
            const u32 set = g.nodes.back().id;
            if (!apply(es::set_node_variable(g, cat, set, var)) || !apply(es::connect_data(g, cat, id, p.name, set, "value")) ||
                !apply(es::connect_exec(g, cat, last, 0, set))) {
                return std::nullopt;
            }
            last = set;
        }
        if (!t->is_expression) {
            if (!apply(es::connect_exec(g, cat, last, 0, id))) return std::nullopt;
            last = id;
        }
    }
    return g;
}

// A deliberate defect in the generated C++, for the must-fails. Empty when the module has no site for it.
std::string mutate(std::string& cpp, const std::string& kind) {
    const std::size_t call = cpp.find("    callback(0x");
    if ((kind == "port_type" || kind == "drop_port") && call != std::string::npos) {
        const std::size_t end = cpp.find('\n', call);
        if (kind == "drop_port") {
            const std::string line = cpp.substr(call, end - call);
            cpp.erase(call, end - call + 1);
            return "dropped `" + line.substr(4) + "`";
        }
        // callback(0x<hash>ULL, "<port>", <code>, ...: the type code follows the port's closing quote
        const std::size_t code_at = cpp.find("\", ", call) + 3;
        if (code_at > end) return {};
        const int code = std::atoi(cpp.c_str() + code_at);
        const int other = (code + 1) % 8;
        cpp.replace(code_at, std::to_string(code).size(), std::to_string(other));
        return "a port's type code " + std::to_string(code) + " -> " + std::to_string(other);
    }
    if (kind == "get_key_swap") {
        const std::size_t get = cpp.find("::Get(");
        if (get == std::string::npos) return {};
        const std::size_t body_end = cpp.find("\n}\n", get);
        const std::string body = cpp.substr(get, body_end - get);
        static const std::regex hex(R"(0x[0-9a-f]{16}ULL)");
        std::vector<std::pair<std::size_t, std::string>> keys;
        for (auto it = std::sregex_iterator(body.begin(), body.end(), hex); it != std::sregex_iterator() && keys.size() < 2; ++it) {
            if (keys.empty() || keys.front().second != it->str()) keys.push_back({get + static_cast<std::size_t>(it->position()), it->str()});
        }
        if (keys.size() < 2) return {};
        cpp.replace(keys[0].first, keys[0].second.size(), keys[1].second);
        cpp.replace(keys[1].first, keys[1].second.size(), keys[0].second);
        return "Get keys " + keys[0].second + " and " + keys[1].second + " swapped";
    }
    return {};
}

struct Row {
    std::string kind, verdict, stock_asset = "-";
    std::vector<std::string> keys;
};

bool proven_by_class_spec(std::string_view key) {
    return key.starts_with("node:") || key.starts_with("get:") || key.starts_with("getin:");
}

std::size_t proven_types(const es::NodeCatalog& cat, const es::ProofLedger& ledger, std::size_t* available = nullptr) {
    std::size_t proven = 0, avail = 0;
    for (const es::NodeTypeInfo& t : cat.entries()) {
        const es::Proof p = es::node_type_proof(t, ledger);
        avail += p != es::Proof::Unavailable;
        proven += p == es::Proof::Proven;
    }
    if (available) *available = avail;
    return proven;
}

// The census ledger plus every key a passing class proved, written with the census's own header and loaded
// back the editor's way. Prints the node types with a complete proven form before and after.
int merge_ledger(const es::NodeCatalog& cat, const fs::path& in, const fs::path& out, const std::map<std::string, Row>& rows) {
    const std::optional<es::LedgerStamp> header = es::ProofLedger::stamp_of_file(in);
    if (!header) return std::printf("CLASS-SPEC FAIL the ledger %s has no complete stamp header\n", in.string().c_str()), 1;
    es::LedgerStamp expected = *header;
    expected.codegen_fingerprint = es::codegen_fingerprint();
    expected.oracle_fingerprint = es::oracle_fingerprint();
    const auto before = es::ProofLedger::load(in, expected);
    if (!before.has_value() || before.value().stale()) {
        return std::printf("CLASS-SPEC FAIL the ledger %s does not load fresh for this build\n", in.string().c_str()), 1;
    }
    std::map<std::string, std::vector<std::string>, std::less<>> sources;
    for (std::string_view key : before.value().keys_with_prefix("")) {
        const auto src = before.value().sources(key);
        sources.emplace(std::string(key), std::vector<std::string>(src.begin(), src.end()));
    }
    std::size_t added = 0;
    for (const auto& [cls, r] : rows) {
        if (r.verdict != "pass") continue;
        for (const std::string& k : r.keys) {
            std::vector<std::string>& src = sources[k];
            added += src.empty();
            if (std::find(src.begin(), src.end(), "classspec") == src.end()) src.push_back("classspec");
        }
    }
    {
        std::ofstream o(out, std::ios::binary);
        o << es::ProofLedger::text(*header, sources);
    }
    const auto after = es::ProofLedger::load(out, expected);
    if (!after.has_value() || after.value().stale()) return std::printf("CLASS-SPEC FAIL the merged ledger does not load back fresh\n"), 1;
    std::size_t available = 0;
    const std::size_t was = proven_types(cat, before.value(), &available), now = proven_types(cat, after.value());
    std::printf("CLASS-SPEC ledger: %zu keys, %zu new from the class spec; node types with a complete proven form: %zu -> %zu of %zu\n",
                sources.size(), added, was, now, available);
    for (const es::NodeTypeInfo& t : cat.entries()) {
        if (es::node_type_proof(t, after.value()) == es::Proof::Proven && es::node_type_proof(t, before.value()) != es::Proof::Proven) {
            std::printf("  newly proven: %s\n", t.name.c_str());
        }
    }
    return 0;
}

}  // namespace

int run_class_spec(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --class-spec <catalog-dir> <exit-pins.tsv> <work-dir> <out.tsv> [--batch N] [--class NAME]... "
                    "[--bind-dir DIR] [--mutate port_type|drop_port|get_key_swap] [--ledger-in TSV --ledger-out TSV]\n");
        return 64;
    }
    const fs::path catalog_dir = argv[2], work = argv[4], out_path = argv[5];
    fs::path bind_dir = catalog_dir, ledger_in, ledger_out;
    std::size_t batch = 24;
    std::set<std::string> only;
    std::string mutant;
    for (int i = 6; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--batch") batch = (std::max<std::size_t>)(1, std::strtoul(argv[i + 1], nullptr, 10));
        else if (a == "--class") only.insert(argv[i + 1]);
        else if (a == "--bind-dir") bind_dir = argv[i + 1];
        else if (a == "--mutate") mutant = argv[i + 1];
        else if (a == "--ledger-in") ledger_in = argv[i + 1];
        else if (a == "--ledger-out") ledger_out = argv[i + 1];
        else return std::printf("CLASS-SPEC FAIL unknown argument %s\n", a.c_str()), 64;
    }
    if (!mutant.empty() && mutant != "port_type" && mutant != "drop_port" && mutant != "get_key_swap") {
        return std::printf("CLASS-SPEC FAIL unknown --mutate %s\n", mutant.c_str()), 64;
    }
    if (ledger_in.empty() != ledger_out.empty()) return std::printf("CLASS-SPEC FAIL --ledger-in and --ledger-out go together\n"), 64;
    const auto cat = es::NodeCatalog::load(catalog_dir, argv[3]);
    if (!cat.has_value()) return std::printf("CLASS-SPEC FAIL catalogue: %s\n", first_message(cat.diagnostics()).c_str()), 1;
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) return std::printf("CLASS-SPEC FAIL %s\n", first_message(toolset.diagnostics()).c_str()), 1;
    const std::map<std::string, ShippedBind> shipped = shipped_binds(bind_dir);
    std::map<std::string, std::vector<u64>> get_keys;
    std::set<u64> vocab;
    for (const auto& r : tsv_rows(catalog_dir / "EXPRESSION_GET_DISPATCH.tsv")) {
        if (r.size() < 4 || r[0] == "class") continue;
        const u64 h = std::strtoull(r[3].c_str(), nullptr, 16);
        get_keys[r[0]].push_back(h);
        vocab.insert(h);
    }
    const std::vector<u64> vocabulary(vocab.begin(), vocab.end());

    std::map<std::string, Row> rows;
    std::vector<const es::NodeTypeInfo*> candidates;
    std::size_t unplaceable = 0;
    for (const es::NodeTypeInfo& t : cat.value().entries()) {
        if (t.role != es::NodeRole::Bind && t.role != es::NodeRole::Expression) continue;
        if (!only.empty() && only.count(t.name) == 0) continue;
        if (!t.unsupported.empty()) {
            ++unplaceable;
            continue;
        }
        Row& r = rows[t.name];
        r.kind = t.is_expression ? "expression" : "exec";
        const auto s = shipped.find(t.bind_class);
        if (t.bind_class.empty() || s == shipped.end()) {
            r.verdict = "no_stock_bind";
            continue;
        }
        r.stock_asset = s->second.asset;
        candidates.push_back(&t);
    }
    for (const std::string& name : only) {
        if (rows.count(name) == 0) return std::printf("CLASS-SPEC FAIL %s is not a placeable game class\n", name.c_str()), 1;
    }

    fs::create_directories(work);
    std::size_t dlls = 0, mutated = 0;
    // A batch that fails to build or host-check is split into single classes, so one bad class cannot fail its neighbours.
    // Aliases bind under one shared typehash, and two of them in one module would merge their Bind calls: each
    // round holds at most one class per typehash.
    std::vector<std::vector<const es::NodeTypeInfo*>> rounds;
    std::map<u64, std::size_t> seen;
    for (const es::NodeTypeInfo* t : candidates) {
        const std::size_t round = seen[shipped.at(t->bind_class).typehash]++;
        if (rounds.size() <= round) rounds.emplace_back();
        rounds[round].push_back(t);
    }
    std::vector<std::vector<const es::NodeTypeInfo*>> queue;
    for (const auto& round : rounds) {
        for (std::size_t i = 0; i < round.size(); i += batch) {
            queue.emplace_back(round.begin() + i, round.begin() + (std::min)(round.size(), i + batch));
        }
    }
    for (std::size_t q = 0; q < queue.size(); ++q) {
        const auto group = queue[q];
        const std::string name = "class_spec_" + std::to_string(q);
        std::string why, applied;
        std::map<std::string, u32> node_of;
        std::optional<es::GeneratedModule> gen;
        std::optional<es::BuiltScriptModule> built;
        if (const auto g = spec_graph(cat.value(), group, node_of, why)) {
            auto generated = es::generate(*g, cat.value(), echo::model::Document{}, name);
            if (generated.has_value()) gen = std::move(generated.value());
            else why = "generate: " + first_message(generated.diagnostics());
        }
        if (gen) {
            std::string cpp = gen->cpp;
            if (!mutant.empty()) {
                applied = mutate(cpp, mutant);
                mutated += !applied.empty();
            }
            auto dll = es::build_script_dll(toolset.value(), cpp, echo::keys::map_scoped("class_spec", name).value(), work / name);
            if (dll.ok()) built = std::move(dll.value());
            else why = "build: " + first_message(dll.diagnostics());
        }
        bool ok = built.has_value();
        if (ok) {
            ++dlls;
            const echo::Status checked = es::script_host_check(built->dll, gen->types);
            ok = checked.ok();
            if (!ok) why = "I8 host check: " + first_message(checked.diagnostics());
        }
        if (!ok && group.size() > 1) {
            std::printf("%s failed (%s); splitting it\n", name.c_str(), why.c_str());
            for (const es::NodeTypeInfo* t : group) queue.push_back({t});
            continue;
        }
        if (!ok) {
            rows[group.front()->name].verdict = "fail:" + why;
            continue;
        }
        std::string capture_error;
        const std::vector<BoundPort> bound = capture_bound_ports(built->dll, capture_error);
        const HMODULE h = LoadLibraryW(built->dll.wstring().c_str());
        const auto opened = es::ScriptModule::open(package(built->dll, built->pdb), name);
        for (const es::NodeTypeInfo* t : group) {
            Row& r = rows[t->name];
            const ShippedBind& stock = shipped.at(t->bind_class);
            PortSet ours;
            bool resolved = true;
            for (const BoundPort& b : bound) {
                if (b.typehash != stock.typehash || b.expression != t->is_expression) continue;
                ours.insert({b.port, b.code});
                resolved &= b.resolved;
            }
            std::string problem;
            if (!capture_error.empty()) problem = "setup_bindings: " + capture_error;
            else if (!resolved) problem = "Bind passed a null offset or setter out-parameter";
            else if (ours != stock.ports) problem = "Bind differs from the shipped Bind: ours " + port_list(ours) + "; shipped " + port_list(stock.ports);
            if (problem.empty() && t->is_expression) {
                std::map<u64, InputWidth> widths;
                if (const auto s = cat.value().schema().find(t->bind_class); s != cat.value().schema().end()) {
                    widths = input_widths(s->second);
                }
                if (h == nullptr || !opened.has_value()) problem = "the built module does not open here";
                else if (const std::string get = get_round_trip_problem(h, opened.value(), t->bind_class, get_keys[t->bind_class], vocabulary, widths);
                         !get.empty()) {
                    problem = "Get " + get;
                }
            }
            r.verdict = problem.empty() ? "pass" : "fail:" + problem;
            if (!problem.empty()) {
                std::printf("FAIL %s: %s\n", t->name.c_str(), problem.c_str());
                continue;
            }
            const u32 node = node_of.at(t->name);
            std::set<std::string> keys;
            for (const es::FeatureUse& f : gen->features) {
                if (f.node == node && proven_by_class_spec(gen->feature_keys[f.key])) keys.insert(gen->feature_keys[f.key]);
            }
            r.keys.assign(keys.begin(), keys.end());
        }
        if (h != nullptr) FreeLibrary(h);
        std::printf("%s: %zu class(es) built and host-checked%s\n", name.c_str(), group.size(), applied.empty() ? "" : (", mutant: " + applied).c_str());
    }

    std::ofstream out(out_path, std::ios::binary);
    out << "## C4 class spec (S3 P2). Generated by mod_load --class-spec from the user's own catalogue tables; not committed.\n"
           "## pass: built, passed the I8 host check, its Bind declared the shipped Bind's ports and type codes, and an\n"
           "## expression's Get answered every shipped key. keys: the node:/get:/getin: keys that run proved.\n"
           "class\tkind\tverdict\tstock_asset\tkeys\n";
    std::map<std::string, std::size_t> histogram;
    std::size_t failed = 0, exec_pass = 0, expr_pass = 0, exec_rows = 0;
    for (const auto& [cls, r] : rows) {
        std::string keys;
        for (const std::string& k : r.keys) keys += (keys.empty() ? "" : ",") + k;
        out << cls << '\t' << r.kind << '\t' << r.verdict << '\t' << r.stock_asset << '\t' << (keys.empty() ? "-" : keys) << '\n';
        const std::string head = r.verdict.substr(0, r.verdict.find(':'));
        ++histogram[r.kind + " " + head];
        failed += head == "fail";
        exec_rows += r.kind == "exec";
        exec_pass += r.kind == "exec" && r.verdict == "pass";
        expr_pass += r.kind == "expression" && r.verdict == "pass";
    }
    out.close();
    for (const auto& [verdict, n] : histogram) std::printf("  %-28s %zu\n", verdict.c_str(), n);
    std::printf("CLASS-SPEC %zu placeable classes (%zu not placeable, skipped): exec %zu (pass %zu), expression %zu (pass %zu); %zu DLLs\n",
                rows.size(), unplaceable, exec_rows, exec_pass, rows.size() - exec_rows, expr_pass, dlls);
    if (!mutant.empty() && mutated == 0) return std::printf("CLASS-SPEC FAIL the %s mutant found no site\n", mutant.c_str()), 1;
    int rc = failed == 0 ? 0 : 1;
    if (!ledger_in.empty() && merge_ledger(cat.value(), ledger_in, ledger_out, rows) != 0) rc = 1;
    std::printf("CLASS-SPEC %s: %zu fail\n", rc == 0 ? "PASS" : "FAIL", failed);
    return rc;
}
