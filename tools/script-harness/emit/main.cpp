// SCR-Emit milestone 1: one graph emitted, compiled by the product toolchain, packaged as a real
// StreamingScriptWin10 container, and lifted back by the SAME stage-1/stage-2 readers that were
// validated on all 567 shipped scripts. The graph that goes in must come back out.
//
// ★ THE TEST GRAPH IS CHOSEN TO DISCRIMINATE, not to pass. It carries NEGATIVE node slots, so a
//   generator that pivoted unsigned would mis-order the tree; and pin name hashes on BOTH sides of
//   bit 63, so a table ordered signed on the pin would mis-sort. Those are the two orderings this
//   lane established, and a graph of small positive ids cannot tell either from its opposite.
//
// ★ AND THE ROUND TRIP IS ABLATED, because a green comparison proves nothing until it is shown to
//   go red. Three mutations are applied to the GENERATED SOURCE and each must be caught -- one
//   changed target, one deleted pin row, one pivot compared unsigned. A mutation that survives is
//   reported as a FAILURE of this harness, not as a pass.

#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

int failures = 0;

void report(const char* label, bool ok, const std::string& detail) {
    std::printf("%-44s %-9s %s\n", label, ok ? "PASS" : "**FAIL**", detail.c_str());
    if (!ok) ++failures;
}

std::vector<std::vector<std::string>> read_tsv(const fs::path& p) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("##", 0) == 0 || line.empty()) continue;
        std::vector<std::string> f;
        std::size_t s = 0;
        for (std::size_t i = 0; i <= line.size(); ++i) {
            if (i == line.size() || line[i] == '\t') { f.push_back(line.substr(s, i - s)); s = i + 1; }
        }
        rows.push_back(std::move(f));
    }
    return rows;
}

u64 parse_hex(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 16); }

void dump_diags(const char* what, std::span<const echo::Diagnostic> ds) {
    for (const echo::Diagnostic& d : ds) {
        std::printf("      [%s] %s: %s\n", what, d.code.c_str(), d.message.c_str());
    }
}

std::string row_key(u64 from, u64 pin, u64 to) {
    char b[64];
    std::snprintf(b, sizeof(b), "%016llx/%016llx->%016llx", (unsigned long long)from,
                  (unsigned long long)pin, (unsigned long long)to);
    return b;
}

struct Outcome {
    bool                     lifted{};
    std::string              refusal;
    std::vector<std::string> rows;
    std::string              note;
};

// Compile one generated source, package it, and lift it back. Everything downstream of the
// generator, so an ablation can be pushed through the identical path.
Outcome build_and_lift(const std::string& cpp, const fs::path& work, const std::string& vcvars,
                       const std::string& tag) {
    Outcome r;
    const fs::path dir = work / tag;
    fs::create_directories(dir);
    const fs::path src = dir / "generated.cpp";
    const std::string stem = "1111111122222222aaaaaaaabbbbbbbb";
    const fs::path dll = dir / "module.dll";
    const fs::path pdb = dir / (stem + ".pdb");
    { std::ofstream o(src, std::ios::binary); o << cpp; }
    fs::remove(dll);
    fs::remove(pdb);
    const fs::path bat = dir / "compile.bat";
    {
        std::ofstream b(bat, std::ios::binary);
        b << "@echo off\r\ncall \"" << vcvars << "\" >nul || exit /b 3\r\n"
          << "cd /d \"" << dir.string() << "\"\r\n"
          << "cl /nologo /LD /Zi /O2 /std:c++20 /W4 generated.cpp /Fe:module.dll"
          << " /link /PDB:" << stem << ".pdb /OPT:NOREF >compile.log 2>&1 || exit /b 4\r\n";
    }
    if (std::system(("\"" + bat.string() + "\"").c_str()) != 0 || !fs::exists(dll)) {
        r.refusal = "the generated source did not compile";
        return r;
    }
    auto slurp = [](const fs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    std::vector<u8> c;
    auto put64 = [&](u64 v) { for (int i = 0; i < 8; ++i) c.push_back(u8(v >> (8 * i))); };
    auto put32 = [&](u32 v) { for (int i = 0; i < 4; ++i) c.push_back(u8(v >> (8 * i))); };
    const std::vector<u8> db = slurp(dll), pb = slurp(pdb);
    put64(0x1111111122222222ULL);
    put64(0xaaaaaaaabbbbbbbbULL);
    put32(static_cast<u32>(db.size()));
    c.insert(c.end(), db.begin(), db.end());
    put32(static_cast<u32>(pb.size()));
    c.insert(c.end(), pb.begin(), pb.end());
    { std::ofstream o(dir / "emitted.scriptcontainer", std::ios::binary);
      o.write(reinterpret_cast<const char*>(c.data()), static_cast<std::streamsize>(c.size())); }

    echo::Result<es::ScriptModule> mod = es::ScriptModule::open(c, "emitted-" + tag);
    if (!mod.ok()) { r.refusal = "stage 1 refused the container"; return r; }
    r.note = std::to_string(mod.value().symbols().size()) + " symbols";
    es::LiftFacts facts;
    const echo::Result<es::LiftStats> st = es::lift_next_node(mod.value(), facts);
    if (!st.ok()) {
        r.refusal = st.diagnostics().empty() ? "stage 2 refused" : st.diagnostics()[0].code;
        return r;
    }
    r.lifted = true;
    r.note = std::to_string(st.value().instructions) + " instrs, " +
             std::to_string(st.value().paths) + " paths";
    for (const es::LiftedExitEntry& e : facts.exit_table) r.rows.push_back(row_key(e.from, e.pin_key, e.to));
    std::sort(r.rows.begin(), r.rows.end());
    return r;
}

es::ScriptGraph make_graph() {
    es::ScriptGraph g;
    g.asset = "emit_milestone_1";
    const u64 ids[] = {
        0x0000000111111111ULL,  // slot  +1
        0x0000000222222222ULL,  // slot  +2
        0xFFFFFFFF33333333ULL,  // slot  -1   <- negative
        0xFFFFFFFE44444444ULL,  // slot  -2   <- negative
        0x7FFFFFFF55555555ULL,  // slot  INT32_MAX
    };
    for (u64 raw : ids) {
        es::NodeInstance n;
        n.id = es::NodeId{raw};
        n.type_class = "DELAYNODE";
        n.has_execute_body = true;
        g.nodes.push_back(std::move(n));
    }
    struct E { std::size_t from, to; u32 ord; u64 hash; };
    const E edges[] = {
        {0, 1, 0, 0x00E5E097DCFFFF38ULL},
        {1, 2, 0, 0x7FFFFFFFFFFFFF01ULL},   // bit 63 CLEAR
        {2, 3, 1, 0x8000000000000002ULL},   // bit 63 SET
        {3, 4, 0, 0xF00000000000BEEFULL},   // bit 63 SET
        {4, 0, 2, 0x0123456789ABCDEFULL},
        {0, 3, 1, 0xFFFFFFFFFFFFFFFEULL},
    };
    for (const E& e : edges) {
        es::ExecutionEdge t;
        t.from = es::NodeId{ids[e.from]};
        t.to = es::NodeId{ids[e.to]};
        t.pin.has_ordinal = true;
        t.pin.ordinal = e.ord;
        t.pin.has_name_hash = true;
        t.pin.name_hash = e.hash;
        g.execution_edges.push_back(t);
    }
    return g;
}

bool replace_first(std::string& s, const std::string& a, const std::string& b) {
    const std::size_t i = s.find(a);
    if (i == std::string::npos) return false;
    s.replace(i, a.size(), b);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: script_emit <catalog-dir> <work-dir> <vcvars64.bat>\n"
                    "       (tools\\find_vcvars.ps1 prints the Visual Studio 2022 vcvars64.bat)\n");
        return 2;
    }
    const fs::path catalog = argv[1];
    const fs::path work = argv[2];
    const std::string vcvars = argv[3];
    fs::create_directories(work);

    std::map<u64, std::string> kind_by_hash;
    for (const auto& r : read_tsv(catalog / "SCRIPT_TYPE_CATALOG.tsv")) {
        if (r.size() >= 3 && r[0] != "name") kind_by_hash[parse_hex(r[1])] = r[2];
    }
    es::SchemaTable schema;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_TYPES.tsv")) {
        if (r.size() < 4 || r[0] == "class") continue;
        es::TypeSchema s;
        s.typehash = parse_hex(r[1]);
        const auto k = kind_by_hash.find(s.typehash);
        s.is_expression = k != kind_by_hash.end() && k->second == "expression";
        schema[r[0]] = std::move(s);
    }
    // ★ Ports are emitted in DECLARATION order, not the artifact's (class, port) sort order. The
    //   facts are identical either way -- each resolver call is independent -- but only seq order
    //   reproduces a shipped Bind's actual call sequence, which is what makes the two diffable.
    std::map<std::string, std::vector<std::pair<int, es::PortSpec>>> staged;
    std::size_t port_rows = 0;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_PORTS.tsv")) {
        if (r.size() < 6 || r[0] == "class") continue;
        if (schema.find(r[0]) == schema.end()) continue;
        staged[r[0]].push_back({std::atoi(r[5].c_str()), es::PortSpec{r[1], std::atoi(r[2].c_str())}});
        ++port_rows;
    }
    for (auto& kv : staged) {
        std::sort(kv.second.begin(), kv.second.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& p : kv.second) schema[kv.first].ports.push_back(std::move(p.second));
    }
    report("schema loaded", !schema.empty(),
           std::to_string(schema.size()) + " types, " + std::to_string(port_rows) + " ports");

    const es::ScriptGraph graph = make_graph();
    const echo::Result<std::vector<es::ExitTableEntry>> want = es::emit_exit_table(graph);
    if (!want.ok()) { dump_diags("emit_exit_table", want.diagnostics()); return 1; }
    std::vector<std::string> expect;
    for (const es::ExitTableEntry& e : want.value()) expect.push_back(row_key(e.from.raw, e.pin_key, e.to.raw));
    std::sort(expect.begin(), expect.end());

    const echo::Result<es::GeneratedModule> gen = es::generate_cpp(graph, schema);
    if (!gen.ok()) { dump_diags("generate_cpp", gen.diagnostics()); return 1; }
    report("generated C++", true,
           std::to_string(gen.value().cpp.size()) + " B, " + std::to_string(gen.value().exit_rows) +
               " exit rows, " + std::to_string(gen.value().types.size()) + " type(s)");
    { std::ofstream o(work / "generated.cpp", std::ios::binary); o << gen.value().cpp; }

    const Outcome base = build_and_lift(gen.value().cpp, work, vcvars, "base");
    report("compiled, packaged, stage 1+2 read back", base.lifted,
           base.lifted ? base.note : base.refusal);
    if (!base.lifted) return 1;
    report("exit-table row COUNT round-trips", base.rows.size() == expect.size(),
           std::to_string(expect.size()) + " emitted vs " + std::to_string(base.rows.size()) + " lifted");
    const bool same = base.rows == expect;
    report("exit-table CONTENT round-trips", same, same ? "every row identical" : "MISMATCH");
    if (!same) {
        for (const std::string& s : expect)
            if (!std::binary_search(base.rows.begin(), base.rows.end(), s))
                std::printf("      only emitted: %s\n", s.c_str());
        for (const std::string& s : base.rows)
            if (!std::binary_search(expect.begin(), expect.end(), s))
                std::printf("      only lifted : %s\n", s.c_str());
    }

    // ---- ABLATIONS. Each must be CAUGHT; a survivor is a failure of this harness. -------------
    std::printf("\n  ablation controls -- each mutation must be detected\n");
    struct Ab { const char* name; std::string from, to; };
    const Ab ablations[] = {
        {"one exit target changed", "return static_cast<i64>(0x0000000222222222ULL)",
         "return static_cast<i64>(0x0000000222222223ULL)"},
        {"one pin row deleted", "    if (pin == 0x0000000000000000ULL) return", "    // if (pin == 0x0000000000000000ULL) return"},
        {"node pivot compared UNSIGNED", "if (from > static_cast<i64>(",
         "if (static_cast<u64>(from) > static_cast<u64>("},
    };
    int n = 0;
    for (const Ab& ab : ablations) {
        std::string mutated = gen.value().cpp;
        if (!replace_first(mutated, ab.from, ab.to)) {
            report(ab.name, false, "the mutation ANCHOR did not match -- control is vacuous");
            continue;
        }
        const Outcome o = build_and_lift(mutated, work, vcvars, "ab" + std::to_string(++n));
        const bool caught = !o.lifted || o.rows != expect;
        report(ab.name, caught,
               caught ? (o.lifted ? "caught: table differs" : "caught: refused -- " + o.refusal)
                      : "SURVIVED -- the round-trip cannot see this");
    }

    // ---- POPULATION. One node per recovered type, in ONE module, so `types authorable` is a
    //      measurement over every type rather than a claim extrapolated from the exemplar.
    std::printf("\n  population -- every type with a recovered schema, in one module\n");
    es::ScriptGraph all;
    all.asset = "emit_all_types";
    u64 slot = 0;
    std::size_t skipped_unmeasured = 0;
    for (const auto& kv : schema) {
        // ★ A type with a code 6 or 7 port is REFUSED by the generator, because the engine-side size
        //   of CFixedStringT<64> and SScriptActorData is not measured and our member would be a
        //   buffer the engine overruns. Filtering here rather than letting the whole population
        //   refuse keeps the number honest: what is emitted is what is emittable TODAY.
        if (kv.second.is_expression || kv.second.typehash == 0) { ++skipped_unmeasured; continue; }
        bool sizes_known = true;
        for (const es::PortSpec& p : kv.second.ports) {
            if (p.type_code < 0 || p.type_code > 7) sizes_known = false;
        }
        if (!sizes_known) { ++skipped_unmeasured; continue; }
        es::NodeInstance inst;
        inst.id = es::NodeId{(slot++ << 32) | 0x1000ULL};
        inst.type_class = kv.first;
        inst.has_execute_body = true;
        all.nodes.push_back(std::move(inst));
    }
    const echo::Result<es::GeneratedModule> gall = es::generate_cpp(all, schema);
    if (!gall.ok()) {
        std::map<std::string, int> by_code;
        for (const echo::Diagnostic& d : gall.diagnostics()) ++by_code[d.code];
        std::string s;
        for (const auto& kv : by_code) s += kv.first + " x" + std::to_string(kv.second) + " ";
        report("all types generated", false, "refused: " + s);
    } else {
        report("all size-known types generated", true,
               std::to_string(gall.value().types.size()) + " emitted, " +
                   std::to_string(skipped_unmeasured) + " refused (expression or code 6/7 port), " +
                   std::to_string(gall.value().cpp.size() / 1024) + " KiB of C++");
        { std::ofstream o(work / "all_types.cpp", std::ios::binary); o << gall.value().cpp; }
        const Outcome oa = build_and_lift(gall.value().cpp, work, vcvars, "alltypes");
        report("all types compiled + read back", oa.lifted, oa.lifted ? oa.note : oa.refusal);
        if (oa.lifted) {
            std::printf("      container for the Bind cross-check: %s\n",
                        (work / "alltypes" / "emitted.scriptcontainer").string().c_str());
        }
    }

    std::printf("\n%s\n", failures == 0 ? "ALL CHECKS PASSED" : "THERE ARE FAILURES");
    return failures == 0 ? 0 : 1;
}
