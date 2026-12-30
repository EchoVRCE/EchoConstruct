// S1 differential: does a module built by the freestanding toolchain behave like the stock one?
//
// For each gamemode script (the 261 the gamemode levels' CScriptCRWin10 rows reference; --all for
// the 567), the stock `next_node` is lifted into an execution graph, emitted by the product codegen,
// built by `build_script_dll`, and then BOTH modules' `next_node` are called on the CPU over the
// same probe set. The bar is equal results on every probe, not equal bytes.
//
// What this covers: the execution edge list, and the whole build path it passes through (codegen,
// cl, link, pe_validate). What it does not: node bodies, expressions and variables, which the
// codegen does not emit yet. Every node gets one fixture type because `next_node` never looks at
// node types.
//
// The probe set is taken from BOTH sides' tables (the stock lift and the table our module was
// emitted from), so an edge our module drops is still probed through the stock side. `next_node` depends on its arguments only through comparisons with
// constants in its body; each constant, its neighbours, and the 32-bit forms of each node id give a
// representative for every class. Two ablations per run must go red, or the run fails.

#include "harness.hpp"

#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::i64;
using echo::u64;

namespace {

using NextNodeFn = i64 (*)(i64, u64);

constexpr const char* kGamemodeLevels[] = {
    "mpl_arena_a",      "mpl_combat_combustion", "mpl_combat_dyson",  "mpl_combat_fission",
    "mpl_combat_gauss", "r14_glb_global_mp",     "mpl_lobby_b_arena",
};
constexpr const char* kFixtureType = "S1FIXTURENODE";
constexpr u64 kNowhere = 0xDEADBEEFCAFEF00DULL;

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

// Containers ship as `0x<HASH>.bin`, or under a readable stem whose rad_hash is the asset hash.
std::map<u64, fs::path> index_containers(const fs::path& dir) {
    std::map<u64, fs::path> by_hash;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        const std::string stem = e.path().stem().string();
        const u64 h = stem.rfind("0x", 0) == 0 ? std::stoull(stem.substr(2), nullptr, 16)
                                                : static_cast<u64>(echo::rad_hash(stem));
        by_hash[h] = e.path();
    }
    return by_hash;
}

// SScriptCD::SProperties rows: a 56-byte descriptor whose +8 is the table's byte size, then 720-byte
// rows with `scriptasset` at +32 (cr_shapes.gen.cpp).
static bool read_level_scripts(const fs::path& cr, std::set<u64>& out, std::string& why) {
    const std::vector<echo::u8> b = read_bytes(cr);
    u64 table = 0;
    if (b.size() < 56) {
        why = cr.string() + " is missing or shorter than its descriptor";
        return false;
    }
    std::memcpy(&table, b.data() + 8, 8);
    if (table % 720 != 0 || 56 + table > b.size()) {
        why = cr.string() + ": table size " + std::to_string(table) + " is not whole 720-byte rows";
        return false;
    }
    for (u64 off = 56; off < 56 + table; off += 720) {
        u64 asset = 0;
        std::memcpy(&asset, b.data() + off + 32, 8);
        if (asset != 0) out.insert(asset);
    }
    return true;
}

bool gamemode_assets(const fs::path& corpus, std::set<u64>& out, std::string& why) {
    for (const char* level : kGamemodeLevels) {
        if (!read_level_scripts(corpus / "CScriptCRWin10" / (std::string(level) + ".bin"), out, why)) return false;
    }
    return true;
}

namespace {

struct Loaded {
    HMODULE    module{};
    NextNodeFn next_node{};
};

std::optional<Loaded> load_next_node(const fs::path& dll, const es::ScriptModule& m) {
    const auto sym = m.symbols().find("next_node");
    if (sym == m.symbols().end()) return std::nullopt;
    // Relocations are applied; no DllMain runs and nothing is imported.
    const HMODULE h = LoadLibraryExW(dll.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (h == nullptr) return std::nullopt;
    return Loaded{h, reinterpret_cast<NextNodeFn>(reinterpret_cast<const char*>(h) + sym->second)};
}

void add_node_probes(std::set<u64>& nodes, u64 n) {
    const u64 low = n & 0xFFFFFFFFull;
    for (const u64 v : {n, n - 1, n + 1, low, low | 0xFFFFFFFF00000000ull}) nodes.insert(v);
}

struct Comparison {
    u64         probes{};
    u64         disagreements{};
    std::string first_disagreement;
};

Comparison compare(NextNodeFn stock, NextNodeFn ours, const std::vector<es::LiftedExitEntry>& a,
                   const std::vector<es::LiftedExitEntry>& b) {
    std::set<u64> nodes{0, 1, 2, 3, ~0ull, 0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull, kNowhere};
    std::set<u64> pins{0, 1, 2, 3, ~0ull, kNowhere};
    for (const auto* table : {&a, &b}) {
        for (const es::LiftedExitEntry& e : *table) {
            add_node_probes(nodes, e.from);
            add_node_probes(nodes, e.to);
            pins.insert(e.pin_key);
            pins.insert(e.pin_key + 1);
        }
    }
    Comparison c;
    for (const u64 n : nodes) {
        for (const u64 p : pins) {
            const i64 expected = stock(static_cast<i64>(n), p);
            const i64 got = ours(static_cast<i64>(n), p);
            ++c.probes;
            if (expected != got && c.disagreements++ == 0) {
                c.first_disagreement = "next_node(" + hex(n) + ", " + hex(p) + "): stock " +
                                       hex(static_cast<u64>(expected)) + ", ours " +
                                       hex(static_cast<u64>(got));
            }
        }
    }
    return c;
}

struct ScriptResult {
    bool        compared{};
    std::string refused;   // why it was not compared
    std::string refusal_code;
    bool        stock_lift_empty{};   // the stock next_node lifted to no exits, hence no nodes
    Comparison  cmp;
    std::size_t edges{};
    bool        our_lift_ok{};   // reported for the codegen packets; not part of the verdict
};

// Stock container -> lifted graph -> codegen -> freestanding build -> both next_node on the CPU.
// `ablate` mutates the graph before emission and exists only for the must-go-red controls.
ScriptResult run_one(const es::MsvcToolset& toolset, u64 asset, const fs::path& container,
                     const fs::path& work, void (*ablate)(es::ScriptGraph&) = nullptr) {
    ScriptResult r;
    auto stock = es::ScriptModule::open(read_bytes(container), hex(asset));
    if (!stock.ok()) {
        r.refused = "stock container: " + stock.diagnostics().front().message;
        return r;
    }
    es::LiftFacts stock_facts;
    stock_facts.asset = hex(asset);
    if (auto lifted = es::lift_next_node(stock.value(), stock_facts); !lifted.ok()) {
        r.refused = "stock lift: " + lifted.diagnostics().front().message;
        return r;
    }
    r.stock_lift_empty = stock_facts.exit_table.empty() && stock_facts.default_exits.empty();
    es::LiftFacts exits_only;
    exits_only.asset = stock_facts.asset;
    exits_only.exit_table = stock_facts.exit_table;
    exits_only.default_exits = stock_facts.default_exits;
    auto graph = es::assemble_graph(exits_only);
    if (!graph.ok()) {
        r.refused = "assemble: " + graph.diagnostics().front().message;
        return r;
    }
    es::ScriptGraph& g = graph.value();
    for (es::NodeInstance& n : g.nodes) n.type_class = kFixtureType;
    if (ablate) ablate(g);
    r.edges = g.execution_edges.size();

    es::SchemaTable schema;
    schema[kFixtureType].typehash = 0x5331F1C7u;
    const auto gen = es::generate_cpp(g, schema);
    if (!gen.ok()) {
        r.refusal_code = gen.diagnostics().front().code;
        r.refused = r.refusal_code + ": " + gen.diagnostics().front().message;
        return r;
    }
    const auto key = echo::keys::map_scoped("s1_differential", hex(asset) + (ablate ? "_ablated" : ""));
    const auto built = es::build_script_dll(toolset, gen.value().cpp, key.value(), work / "ours");
    if (!built.ok()) {
        r.refused = built.diagnostics().front().code + ": " + built.diagnostics().front().message;
        return r;
    }

    auto ours = es::ScriptModule::open(package(built.value().dll, built.value().pdb), "ours");
    if (!ours.ok()) {
        r.refused = "our module did not read back: " + ours.diagnostics().front().message;
        return r;
    }
    // Our side's probes come from the table the compiler was given, not from lifting our binary:
    // MSVC turns runs of consecutive ordinal pins into range compares (lea/jbe), which the stage-2
    // lifter's whitelist refuses. The CPU comparison below is the oracle either way.
    const auto emitted = es::emit_exit_table(g);
    if (!emitted.ok()) {
        r.refused = "emit_exit_table: " + emitted.diagnostics().front().message;
        return r;
    }
    std::vector<es::LiftedExitEntry> our_table;
    for (const es::ExitTableEntry& e : emitted.value()) our_table.push_back({e.from.raw, e.pin_key, e.to.raw});
    es::LiftFacts our_facts;
    r.our_lift_ok = es::lift_next_node(ours.value(), our_facts).ok();

    const fs::path stock_dll = work / "stock" / (hex(asset) + ".dll");
    fs::create_directories(stock_dll.parent_path());
    {
        std::ofstream o(stock_dll, std::ios::binary);
        const auto dll = stock.value().dll();
        o.write(reinterpret_cast<const char*>(dll.data()), static_cast<std::streamsize>(dll.size()));
    }
    const auto s = load_next_node(stock_dll, stock.value());
    const auto o = load_next_node(built.value().dll, ours.value());
    if (s && o) {
        r.cmp = compare(s->next_node, o->next_node, stock_facts.exit_table, our_table);
        r.compared = true;
    } else {
        r.refused = "next_node could not be loaded (" + std::string(s ? "ours" : "stock") + ")";
    }
    if (s) FreeLibrary(s->module);
    if (o) FreeLibrary(o->module);
    return r;
}

void drop_first_edge(es::ScriptGraph& g) {
    if (!g.execution_edges.empty()) g.execution_edges.erase(g.execution_edges.begin());
}

void retarget_last_edge(es::ScriptGraph& g) {
    if (g.execution_edges.size() < 2) return;
    es::ExecutionEdge& e = g.execution_edges.back();
    e.to = g.execution_edges.front().to == e.to ? g.execution_edges.front().from
                                                : g.execution_edges.front().to;
}

}  // namespace

int run_differential(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --differential <corpus-dir> <work-dir> [--all]\n");
        return 2;
    }
    const fs::path corpus = argv[2];
    const fs::path work = argv[3];
    const bool all = argc > 4 && std::strcmp(argv[4], "--all") == 0;
    fs::create_directories(work);

    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("%s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    const std::map<u64, fs::path> containers = index_containers(corpus / "StreamingScriptWin10");

    std::set<u64> assets;
    if (all) {
        for (const auto& kv : containers) assets.insert(kv.first);
    } else {
        for (const char* level : kGamemodeLevels) {
            std::string why;
            if (!read_level_scripts(corpus / "CScriptCRWin10" / (std::string(level) + ".bin"), assets, why)) {
                std::printf("REFUSED: %s\n", why.c_str());
                return 1;
            }
        }
    }
    std::printf("toolset MSVC %s; %zu containers; %zu scripts in the %s set\n",
                toolset.value().version.c_str(), containers.size(), assets.size(),
                all ? "full" : "gamemode");

    const auto t0 = std::chrono::steady_clock::now();
    std::size_t compared = 0, equal = 0, missing = 0, our_lifted = 0;
    u64 probes = 0, disagreements = 0, edges = 0;
    std::vector<std::string> not_compared;
    // Node-less stock scripts that codegen refuses on purpose. Qualifying needs BOTH the empty stock
    // lift and the NO_NODES code, so a NO_NODES refusal of a graph with nodes still fails the run.
    std::vector<std::string> refused_by_design;
    std::optional<u64> ablation_subject;
    for (const u64 asset : assets) {
        const auto c = containers.find(asset);
        if (c == containers.end()) {
            ++missing;
            not_compared.push_back(hex(asset) + ": no container ships for this asset");
            continue;
        }
        const ScriptResult r = run_one(toolset.value(), asset, c->second, work);
        if (!r.compared && r.stock_lift_empty && r.refusal_code == "SCR.CODEGEN.NO_NODES") {
            refused_by_design.push_back(hex(asset));
            continue;
        }
        if (!r.compared) {
            not_compared.push_back(hex(asset) + ": " + r.refused.substr(0, 200));
            continue;
        }
        ++compared;
        our_lifted += r.our_lift_ok;
        probes += r.cmp.probes;
        edges += r.edges;
        disagreements += r.cmp.disagreements;
        if (r.cmp.disagreements == 0) ++equal;
        else std::printf("  DIFF %s: %llu of %llu probes, first %s\n", hex(asset).c_str(),
                         static_cast<unsigned long long>(r.cmp.disagreements),
                         static_cast<unsigned long long>(r.cmp.probes), r.cmp.first_disagreement.c_str());
        if (!ablation_subject && r.edges >= 4) ablation_subject = asset;
    }

    std::size_t ablations_caught = 0;
    const std::pair<const char*, void (*)(es::ScriptGraph&)> ablations[] = {
        {"one edge dropped", &drop_first_edge}, {"one edge retargeted", &retarget_last_edge}};
    for (const auto& [label, fn] : ablations) {
        if (!ablation_subject) break;
        const ScriptResult r =
            run_one(toolset.value(), *ablation_subject, containers.at(*ablation_subject), work, fn);
        const bool caught = r.compared && r.cmp.disagreements > 0;
        ablations_caught += caught;
        std::printf("  ablation on %s, %s: %s (%llu disagreements) %s\n",
                    hex(*ablation_subject).c_str(), label, caught ? "CAUGHT" : "**MISSED**",
                    static_cast<unsigned long long>(r.cmp.disagreements), r.refused.c_str());
    }

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("\nscripts in set            %zu\n", assets.size());
    std::printf("compared on the CPU       %zu\n", compared);
    std::printf("identical next_node       %zu / %zu\n", equal, compared);
    std::printf("execution edges emitted   %llu\n", static_cast<unsigned long long>(edges));
    std::printf("probes                    %llu\n", static_cast<unsigned long long>(probes));
    std::printf("disagreements             %llu\n", static_cast<unsigned long long>(disagreements));
    std::printf("ablations caught          %zu / 2\n", ablations_caught);
    std::printf("ours lifts back (info)    %zu / %zu\n", our_lifted, compared);
    std::printf("refused by design         %zu (stock lift has no nodes, SCR.CODEGEN.NO_NODES)\n",
                refused_by_design.size());
    for (const std::string& s : refused_by_design) std::printf("  %s\n", s.c_str());
    std::printf("not compared              %zu (%zu with no container)\n", not_compared.size(), missing);
    for (const std::string& s : not_compared) std::printf("  %s\n", s.c_str());
    std::printf("wall clock                %.0f s\n", secs);

    const bool pass = compared + refused_by_design.size() == assets.size() && disagreements == 0 &&
                      ablations_caught == 2;
    std::printf("\ncompared %zu + refused by design %zu of %zu\n", compared, refused_by_design.size(),
                assets.size());
    std::printf("\n%s\n", pass ? "DIFFERENTIAL = 0" : "DIFFERENTIAL FAILED");
    return pass ? 0 : 1;
}
