// `mod_load --expr-sweep`: I2's offline class sweep. Every engine expression class whose `Get` was read
// and whose ports bind is authored into a graph through the edit API (batched several to a DLL), built
// with the export toolchain, host-checked in a child process exactly as an export is (I8), and its
// emitted `Get` asked for every key the shipped `Get` dispatches on. The verdicts go to
// data/scripts/expression_sweep.tsv, which NodeCatalog::load reads: only `pass` rows are authorable.
//
// `mod_load --host-check`: I8's acceptance. Builds checked-in graphs and host-checks each DLL, with
// test switches that reinstate L5's slot-50 stub or make the module spin.

#include "harness.hpp"

#include <echo/scripting/lift_switches.hpp>

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/host_check.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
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

std::vector<std::vector<std::string>> rows_of(const fs::path& p) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> f;
        std::istringstream cells(line);
        for (std::string cell; std::getline(cells, cell, '\t');) f.push_back(cell);
        rows.push_back(std::move(f));
    }
    return rows;
}

std::string first_message(std::span<const echo::Diagnostic> d) {
    std::string m = d.empty() ? std::string("no diagnostic") : d.front().code + " " + d.front().message;
    for (char& ch : m) ch = ch == '\t' || ch == '\n' || ch == '\r' ? ' ' : ch;
    return m.substr(0, 200);
}

std::optional<es::VarKind> kind_for(es::PinType t) {
    for (const es::VarKind k : {es::VarKind::Int, es::VarKind::Real, es::VarKind::Bool, es::VarKind::Symbol,
                                es::VarKind::Actor, es::VarKind::String}) {
        if (es::pin_type_accepts(t, k)) return k;
    }
    return std::nullopt;
}

// On Start, then one Set Variable per output of every class, each fed from that output. Built through
// the edit API, so a class the editor would refuse cannot be swept by a side door.
std::optional<es::AuthoredGraph> sweep_graph(const es::NodeCatalog& cat, const std::vector<const es::NodeTypeInfo*>& classes,
                                             std::string& why, bool reset_seeded) {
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
    for (const es::NodeTypeInfo* e : classes) {
        if (!apply(es::add_node(g, cat, e->name, 0, 200))) return std::nullopt;
        const u32 expr = g.nodes.back().id;
        for (const es::CatalogPort& p : e->ports) {
            if (p.output) {
                const auto kind = kind_for(p.type);
                if (!kind) continue;
                const std::string var = "v" + std::to_string(expr) + "_" + std::to_string(g.variables.size());
                if (!apply(es::add_variable(g, var, *kind)) || !apply(es::add_node(g, cat, es::kSetVariableType, 0, 0))) return std::nullopt;
                const u32 set = g.nodes.back().id;
                if (!apply(es::set_node_variable(g, cat, set, var)) || !apply(es::connect_data(g, cat, expr, p.name, set, "value")) ||
                    !apply(es::connect_exec(g, cat, last, 0, set))) {
                    return std::nullopt;
                }
                last = set;
            } else if (const es::Literal neutral = neutral_literal(p.type);
                       (reset_seeded || !holds_literal(g, expr, p.name, neutral)) && !apply(es::set_literal(g, cat, expr, p.name, neutral))) {
                return std::nullopt;
            }
        }
    }
    return g;
}

struct Built {
    fs::path dll, pdb;
    std::vector<std::string> types;
    double codegen_ms{}, compile_ms{};
};

std::optional<Built> build(const es::AuthoredGraph& g, const es::NodeCatalog& cat, const std::string& name, const fs::path& work,
                           const es::MsvcToolset& toolset, std::string& why, const std::string& mutation = {}) {
    const echo::model::Document doc{};
    const auto t0 = std::chrono::steady_clock::now();
    echo::Result<es::GeneratedModule> gen = es::generate(g, cat, doc, name);
    const auto t1 = std::chrono::steady_clock::now();
    if (!gen.has_value()) {
        why = "generate: " + first_message(gen.diagnostics());
        return std::nullopt;
    }
    std::string cpp = gen.value().cpp;
    if (!mutation.empty()) {
        // L5: slot 50 returned without writing its out-parameters. `type != 1` keeps the rest reachable.
        const std::string slot50 = "static int script_debug_names(i64 type, char*** names, int* count) {\n";
        const std::string setup = "void setup_bindings(EXECUTION_BINDINGS* b) {\n";
        const std::string& at = mutation == "slot50" ? slot50 : setup;
        const std::size_t pos = cpp.find(at);
        if (pos == std::string::npos || (mutation != "slot50" && mutation != "spin")) {
            why = "mutation " + mutation + " found no site in the generated module";
            return std::nullopt;
        }
        cpp.insert(pos + at.size(), mutation == "slot50" ? "    if (type != 1) return 0;\n" : "    for (volatile int spin = 1; spin;) {}\n");
    }
    const auto key = echo::keys::map_scoped("expr_sweep", name);
    const auto built = es::build_script_dll(toolset, cpp, key.value(), work / name);
    const auto t2 = std::chrono::steady_clock::now();
    if (!built.ok()) {
        why = "build: " + first_message(built.diagnostics());
        return std::nullopt;
    }
    const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    return Built{built.value().dll, built.value().pdb, gen.value().types, ms(t0, t1), ms(t1, t2)};
}

}  // namespace

int run_expr_sweep(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --expr-sweep <catalog-dir> <exit-pins.tsv> <work-dir> <out.tsv> [--batch N] [--class NAME]... [--lift-off NAME]... [--mutate reset_seeded]\n");
        return 64;
    }
    const fs::path catalog_dir = argv[2];
    const fs::path work = argv[4];
    const fs::path out_path = argv[5];
    std::size_t batch = 12;
    std::set<std::string> only;
    std::vector<std::string> lift_off;
    bool reset_seeded = false;  // must-fail: every input is set again, also one add_node already seeded
    for (int i = 6; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--batch") == 0) batch = (std::max<std::size_t>)(1, std::strtoul(argv[i + 1], nullptr, 10));
        else if (std::strcmp(argv[i], "--class") == 0) only.insert(argv[i + 1]);
        else if (std::strcmp(argv[i], "--lift-off") == 0) lift_off.emplace_back(argv[i + 1]);
        else if (std::strcmp(argv[i], "--mutate") == 0 && std::strcmp(argv[i + 1], "reset_seeded") == 0) reset_seeded = true;
    }
    if (const std::vector<std::string> unknown = es::set_lift_kinds_off(lift_off); !unknown.empty()) {
        std::printf("SWEEP FAIL: --lift-off: no switch named %s\n", unknown.front().c_str());
        return 2;
    }
    const auto cat = es::NodeCatalog::load(catalog_dir, argv[3], es::ExpressionSweep::Ignored);
    if (!cat.has_value()) {
        std::printf("SWEEP FAIL: catalogue: %s\n", cat.diagnostics().front().message.c_str());
        return 1;
    }
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("SWEEP FAIL: %s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    std::set<std::string> get_read;
    for (const auto& r : rows_of(catalog_dir / "EXPRESSION_GET_READ.tsv")) if (r.size() >= 2 && r[0] != "class") get_read.insert(r[0]);
    for (const auto& r : rows_of(catalog_dir / "EXPRESSION_GET_REFUSED.tsv")) if (!r.empty() && r[0] != "class") get_read.erase(r[0]);
    std::map<std::string, std::vector<u64>> keys;
    std::set<u64> vocab;
    for (const auto& r : rows_of(catalog_dir / "EXPRESSION_GET_DISPATCH.tsv")) {
        if (r.size() < 4 || r[0] == "class") continue;
        const u64 h = std::strtoull(r[3].c_str(), nullptr, 16);
        keys[r[0]].push_back(h);
        vocab.insert(h);
    }
    const std::vector<u64> vocabulary(vocab.begin(), vocab.end());

    struct Row { std::string get_read, ports_ok, host_load = "-", differential = "-", verdict; };
    std::map<std::string, Row> rows;
    std::vector<const es::NodeTypeInfo*> candidates;
    for (const es::NodeTypeInfo& e : cat.value().entries()) {
        if (!e.is_expression || (!only.empty() && only.count(e.name) == 0)) continue;
        Row& r = rows[e.name];
        std::string upper_name = e.name;
        for (char& ch : upper_name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        const bool read = get_read.count(upper_name) != 0;
        r.get_read = read ? "yes" : "no";
        r.ports_ok = !read ? "-" : e.unsupported.empty() ? "yes" : "no";
        if (!read) r.verdict = "refused:no_get_read";
        else if (!e.unsupported.empty()) r.verdict = "refused:ports";
        else candidates.push_back(&e);
    }

    std::size_t dlls = 0;
    double codegen_ms = 0, compile_ms = 0;
    // A batch that fails is split into single classes, so one bad class cannot fail its neighbours.
    std::vector<std::vector<const es::NodeTypeInfo*>> queue;
    for (std::size_t i = 0; i < candidates.size(); i += batch) {
        queue.emplace_back(candidates.begin() + i, candidates.begin() + (std::min)(candidates.size(), i + batch));
    }
    for (std::size_t q = 0; q < queue.size(); ++q) {
        const auto group = queue[q];
        const std::string name = "sweep_" + std::to_string(q);
        std::string why;
        std::optional<Built> built;
        if (const auto g = sweep_graph(cat.value(), group, why, reset_seeded)) built = build(*g, cat.value(), name, work, toolset.value(), why);
        echo::Status checked;
        if (built) {
            ++dlls;
            codegen_ms += built->codegen_ms;
            compile_ms += built->compile_ms;
            checked = es::script_host_check(built->dll, built->types);
            if (!checked.ok()) why = first_message(checked.diagnostics());
        }
        if (group.size() > 1 && (!built || !checked.ok())) {
            std::printf("batch %s failed (%s); splitting it\n", name.c_str(), why.c_str());
            for (const es::NodeTypeInfo* e : group) queue.push_back({e});
            continue;
        }
        for (const es::NodeTypeInfo* e : group) {
            Row& r = rows[e->name];
            if (!built) {
                r.host_load = "fail";
                r.verdict = "fail:" + why;
                continue;
            }
            r.host_load = checked.ok() ? "pass" : "fail";
            if (!checked.ok()) {
                r.verdict = "fail:" + why;
                continue;
            }
            const HMODULE h = LoadLibraryW(built->dll.wstring().c_str());
            const auto opened = es::ScriptModule::open(package(built->dll, built->pdb), name);
            std::string problem = h == nullptr ? "the host-checked module did not load here" : !opened.has_value() ? "its PDB does not open" : "";
            std::map<u64, InputWidth> widths;
            if (const auto s = cat.value().schema().find(e->bind_class); s != cat.value().schema().end()) {
                widths = input_widths(s->second);
            }
            if (problem.empty()) {
                problem = get_round_trip_problem(h, opened.value(), e->bind_class, keys[e->bind_class], vocabulary, widths);
            }
            if (h != nullptr) FreeLibrary(h);
            r.differential = problem.empty() ? "pass" : "fail";
            r.verdict = problem.empty() ? "pass" : "fail:Get " + problem;
        }
        std::printf("%s: %zu class(es) %s\n", name.c_str(), group.size(), built && checked.ok() ? "host-checked" : why.c_str());
    }

    std::ofstream out(out_path, std::ios::binary);
    out << "## I2 class sweep (SCRIPTING_V2_PLAN SC1). Generated by: mod_load --expr-sweep tools/script-harness/catalog\n"
           "## data/script_exit_pins.tsv <work> data/scripts/expression_sweep.tsv. NodeCatalog::load admits an engine\n"
           "## expression class only when its verdict is `pass`: its Get was read, its ports bind, a graph using it\n"
           "## built and passed the I8 host check, and its emitted Get answers every shipped key with its own slot.\n"
           "class\tget_read\tports_ok\thost_load\tdifferential\tverdict\n";
    std::size_t pass = 0, read = 0;
    for (const auto& [cls, r] : rows) {
        out << cls << '\t' << r.get_read << '\t' << r.ports_ok << '\t' << r.host_load << '\t' << r.differential << '\t' << r.verdict << '\n';
        pass += r.verdict == "pass";
        read += r.get_read == "yes";
    }
    std::printf("SWEEP %zu expression classes: %zu with a Get read, %zu candidates, %zu pass; %zu DLLs, codegen %.0f ms, compile %.0f ms\n",
                rows.size(), read, candidates.size(), pass, dlls, codegen_ms, compile_ms);
    return pass == candidates.size() ? 0 : 1;
}

int run_host_check(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --host-check <catalog-dir> <exit-pins.tsv> <work-dir> <graph>... [--mutate slot50|spin] [--timeout-ms N]\n");
        return 64;
    }
    const auto cat = es::NodeCatalog::load(argv[2], argv[3]);
    const auto toolset = es::find_script_toolset();
    if (!cat.has_value() || !toolset.ok()) {
        std::printf("HOST-CHECK FAIL: the catalogue or the toolchain is missing\n");
        return 1;
    }
    std::string mutation;
    auto timeout = std::chrono::milliseconds(10000);
    std::vector<fs::path> graphs;
    for (int i = 5; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mutate") == 0 && i + 1 < argc) mutation = argv[++i];
        else if (std::strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) timeout = std::chrono::milliseconds(std::atoi(argv[++i]));
        else graphs.emplace_back(argv[i]);
    }
    int failed = 0;
    for (const fs::path& file : graphs) {
        std::ifstream in(file, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        const auto g = es::parse_graph(text.str());
        const std::string name = file.stem().string();
        std::string why;
        std::optional<Built> built;
        if (g.has_value()) built = build(g.value(), cat.value(), name, argv[4], toolset.value(), why, mutation);
        else why = "does not parse";
        if (!built) {
            std::printf("HOST-CHECK FAIL %s: %s\n", name.c_str(), why.c_str());
            ++failed;
            continue;
        }
        const auto t0 = std::chrono::steady_clock::now();
        const echo::Status st = es::script_host_check(built->dll, built->types, timeout);
        const double check_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (st.ok()) {
            std::printf("HOST-CHECK PASS %s (codegen %.2f ms, compile %.0f ms, check %.0f ms)\n", name.c_str(), built->codegen_ms,
                        built->compile_ms, check_ms);
        } else {
            std::printf("HOST-CHECK FAIL %s: %s %s (after %.0f ms)\n", name.c_str(), st.diagnostics().front().code.c_str(),
                        st.diagnostics().front().message.c_str(), check_ms);
            ++failed;
        }
    }
    return failed == 0 ? 0 : 1;
}
