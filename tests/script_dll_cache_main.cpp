// SC6 (SCRIPTING_V2_PLAN I5): the script DLL cache, the parallel export compile and the pre-build.
// Measures the compile per graph and an export cold vs warm, then the must-fails: a changed input
// misses, a truncated entry is rebuilt, an edit during a pre-build cannot reach its TU, two caches on
// one store compile a key once (the lock), and eviction keeps the store under its cap in LRU order.
//
//   script_dll_cache_tests <corpus> <scratch> [--mutant no-lock|key-ignores-toolset|no-touch-on-hit|no-verify-on-hit]
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/dll_cache.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/host_check.hpp>
#include <ui/session.hpp>

#include <windows.h>
#include "scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

void print(std::span<const echo::Diagnostic> ds) {
    for (const echo::Diagnostic& d : ds) std::printf("       %s: %s\n", d.code.c_str(), d.message.c_str());
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string fixed(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", v);
    return buf;
}

std::optional<es::AuthoredGraph> edited(const es::Edit& e) {
    if (!e.graph) std::printf("       refused: %s\n", e.refusal.c_str());
    return e.graph;
}

// OnStart -> Delay(seconds) -> Debug Print(message). `seconds` makes each graph's TU distinct.
std::optional<es::AuthoredGraph> delay_graph(const es::NodeCatalog& cat, float seconds) {
    es::AuthoredGraph g;
    g.nodes.push_back({1, std::string(es::kOnStartType), 0, 0, {}});
    std::optional<es::AuthoredGraph> step = edited(es::add_node(g, cat, "DelayNode", 200, 0));
    if (step) step = edited(es::set_literal(*step, cat, 2, "time", {es::PinType::Real, std::bit_cast<echo::u32>(seconds), {}}));
    if (step) step = edited(es::add_node(*step, cat, "DebugPrintNode", 400, 0));
    if (step) step = edited(es::set_literal(*step, cat, 3, "message", {es::PinType::FixedText, 0, "EMK2-SC6"}));
    if (step) step = edited(es::connect_exec(*step, cat, 1, 0, 2));
    if (step) step = edited(es::connect_exec(*step, cat, 2, 0, 3));
    return step;
}

bool commit(echo::ui::EditorSession& session, const std::string& graph, const es::AuthoredGraph& g) {
    const std::shared_ptr<es::GraphStore> store = session.graphs();
    auto after = std::make_shared<const es::AuthoredGraph>(g);
    const std::string text = es::serialize(*after);
    echo::persist::AuthoredCommand authored{
        std::make_unique<es::GraphEditCommand>(store, graph, store->get(graph), after, "edit"),
        echo::persist::JournaledCommand{"script.graph_edit", std::vector<echo::u8>(text.begin(), text.end())}};
    return session.apply(echo::Result<echo::persist::AuthoredCommand>(std::move(authored)));
}

bool attach(echo::ui::EditorSession& session, echo::ActorId actor, const std::string& map, const std::string& graph) {
    auto made = es::ScriptAttachCommand::make(session.document(), actor, es::ScriptAttachCommand::Direction::Attach, map, graph);
    if (!made.has_value()) return print(made.diagnostics()), false;
    return session.apply(echo::Result<echo::persist::AuthoredCommand>(
        echo::persist::AuthoredCommand{std::move(made.value()), echo::persist::JournaledCommand{"script.attach", {}}}));
}

std::vector<echo::u8> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

es::detail::ScriptCacheMutant parse_mutant(std::string_view arm) {
    using M = es::detail::ScriptCacheMutant;
    if (arm == "no-lock") return M::NoLock;
    if (arm == "key-ignores-toolset") return M::KeyIgnoresToolset;
    if (arm == "no-touch-on-hit") return M::NoTouchOnHit;
    if (arm == "no-verify-on-hit") return M::NoVerifyOnHit;
    std::printf("unknown mutant '%s'\n", std::string(arm).c_str());
    std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 && !(argc == 5 && std::string_view(argv[3]) == "--mutant")) {
        std::printf("usage: script_dll_cache_tests <corpus> <scratch> [--mutant <arm>]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* const kUsage = "usage: script_dll_cache_tests <corpus> <scratch> [--mutant <arm>]";
    if (!echo::test::positional_paths_ok(argc, argv, 1, 2, kUsage) || !echo::test::input_exists(argv[1], kUsage)) return 2;
    const fs::path corpus = argv[1], scratch = argv[2];
    const es::detail::ScriptCacheMutant mutant = argc == 5 ? parse_mutant(argv[4]) : es::detail::ScriptCacheMutant::None;
    const fs::path source = ECHO_SOURCE_DIR;
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {corpus})) return 2;
    std::printf("SC6 SCRIPT DLL CACHE (compiles at Idle priority)\n");

    {
        wchar_t saved[MAX_PATH]{};
        const DWORD saved_length = GetEnvironmentVariableW(L"LOCALAPPDATA", saved, MAX_PATH);
        const fs::path fake = scratch / "localappdata";
        fs::create_directories(fake / "EchoEditor", ec);
        SetEnvironmentVariableW(L"LOCALAPPDATA", fake.c_str());
        _wputenv_s(L"LOCALAPPDATA", fake.c_str());
        const std::wstring chosen = echo::chosen_app_data().wstring();   // the test runner's; it goes before LOCALAPPDATA
        _wputenv_s(L"ECHO_APP_DATA", L"");
        check(es::default_script_cache_root() == echo::app_data_root() / "cache" / "scripts" &&
                  echo::app_data_root() == fake / "EchoEditor",
              "the script cache lives under the one app-data root (" + es::default_script_cache_root().string() + ")");
        const std::wstring restore = saved_length > 0 && saved_length < MAX_PATH ? std::wstring(saved, saved_length) : std::wstring();
        SetEnvironmentVariableW(L"LOCALAPPDATA", restore.empty() ? nullptr : restore.c_str());
        _wputenv_s(L"ECHO_APP_DATA", chosen.c_str());
        _wputenv_s(L"LOCALAPPDATA", restore.c_str());
    }

    auto loaded = es::NodeCatalog::load(source / "tools" / "script-harness" / "catalog", source / "data" / "script_exit_pins.tsv");
    check(loaded.has_value(), "the node catalogue loads");
    if (!loaded.has_value()) return print(loaded.diagnostics()), 1;
    const es::NodeCatalog& cat = loaded.value();
    const echo::Result<es::MsvcToolset> toolset = es::find_script_toolset();
    check(toolset.has_value(), "the pinned script toolset is installed");
    if (!toolset.has_value()) return print(toolset.diagnostics()), 1;
    const es::MsvcToolset& msvc = toolset.value();

    echo::ui::EditorSession session;
    session.set_corpus(corpus);
    session.load_names(source / "recon" / "name_recovery" / "symbol_pool.txt");
    session.add_level_roster(source / "recon" / "name_recovery" / "level_names.json");
    const echo::Status opened = session.open_stock_level(corpus, "mpl_arena_a");
    check(opened.ok(), "opened mpl_arena_a");
    if (!opened.ok()) return print(opened.diagnostics()), 1;
    const std::optional<echo::ActorId> host = session.level_script_host();
    check(host.has_value(), "the level has a script host");
    if (!host) return 1;

    const std::string map = "emk2_sc6";
    const auto cache_options = [&](const fs::path& root, unsigned workers = 0) {
        return es::ScriptDllCache::Options{root, 512ull << 20, workers, mutant};
    };
    es::ScriptDllCache cache(cache_options(scratch / "store"));
    std::printf("       workers %u (cores %u)\n", cache.workers(), std::thread::hardware_concurrency());
    check(cache.workers() >= 1 && cache.workers() <= 2 && cache.workers() <= std::max(1u, std::thread::hardware_concurrency() / 2),
          "workers = min(2, half the cores)");

    // ── Measure: one compile per graph, cold, at Idle priority ────────────────────────────────────
    const auto tu_of = [&](const es::AuthoredGraph& g, const std::string& name) -> std::optional<std::string> {
        auto key = echo::keys::map_scoped(map, name);
        auto gen = es::generate(g, cat, session.document(), key.value().name);
        if (!gen.has_value()) return print(gen.diagnostics()), std::nullopt;
        return echo::script_build_source(gen.value().cpp);
    };
    for (const char* fixture : {"sv3", "bench"}) {
        std::ifstream f(source / "tests" / "data" / "script_scenarios" / (std::string(fixture) + ".graph"), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        echo::Result<es::AuthoredGraph> g = es::parse_graph(text);
        const std::optional<std::string> tu = g.has_value() ? tu_of(g.value(), fixture) : std::nullopt;
        check(tu.has_value(), std::string(fixture) + ".graph generates");
        if (!tu) continue;
        const auto t0 = std::chrono::steady_clock::now();
        auto built = es::build_script_dll(msvc, *tu, echo::keys::map_scoped(map, fixture).value(), scratch / "measure" / fixture);
        const double s = seconds_since(t0);
        check(built.has_value(), "MEASURE " + std::string(fixture) + ".graph (" + std::to_string(tu->size()) + " B of C++) compiles cold in " +
                                     fixed(s) + " s at Idle priority");
        if (!built.has_value()) print(built.diagnostics());
    }

    // The same TU built in two directories: the store builds each key in its own temp dir.
    {
        const std::optional<es::AuthoredGraph> g = delay_graph(cat, 0.5f);
        const std::optional<std::string> tu = g ? tu_of(*g, "repro") : std::nullopt;
        const auto key = echo::keys::map_scoped(map, "repro").value();
        auto a = tu ? es::build_script_dll(msvc, *tu, key, scratch / "repro_a") : echo::Result<es::BuiltScriptModule>{};
        auto b = tu ? es::build_script_dll(msvc, *tu, key, scratch / "repro_b_longer_dir") : echo::Result<es::BuiltScriptModule>{};
        check(a.has_value() && b.has_value() && read_file(a.value().dll) == read_file(b.value().dll),
              "one TU builds byte-identical DLLs in two different directories");
    }

    // ── Export: N graphs cold, warm, then one edited ──────────────────────────────────────────────
    constexpr int kGraphs = 6;
    std::vector<std::string> names;
    const int failures_before_authoring = failures;
    for (int i = 0; i < kGraphs; ++i) {
        const std::string name = "g" + std::to_string(i);
        const std::optional<es::AuthoredGraph> g = delay_graph(cat, 1.0f + static_cast<float>(i));
        check(g && commit(session, name, *g) && attach(session, *host, map, name), "authored and attached " + name);
        names.push_back(name);
    }
    if (failures != failures_before_authoring) return 1;
    const auto stage_input = [&](es::ScriptDllCache* c) {
        echo::ScriptStageInput in{&session.document(), session.graphs().get(), &cat, map, scratch / "unused", {}};
        in.cache = c;
        return in;
    };
    const auto export_scripts = [&](const std::string& label, es::ScriptDllCache& c, echo::u64& compiles, double& secs) {
        const echo::u64 before = es::script_compiler_invocations();
        const auto t0 = std::chrono::steady_clock::now();
        echo::Result<std::vector<echo::CompiledScript>> out = echo::compile_scripts(stage_input(&c));
        secs = seconds_since(t0);
        compiles = es::script_compiler_invocations() - before;
        if (!out.has_value()) print(out.diagnostics());
        if (out.has_value()) {
            const echo::Status fresh = echo::verify_compiled_scripts(stage_input(&c), out.value());
            check(fresh.ok(), label + ": every module is the graph's current build");
            if (!fresh.ok()) print(fresh.diagnostics());
        }
        return out;
    };

    // S3 P10: the stage stamps each module's unchecked parts, equal to the preview, and the report lists them.
    {
        es::ScriptDllCache p10_cache(cache_options(scratch / "store_p10"));
        echo::ScriptStageInput in = stage_input(&p10_cache);
        const auto stamped = [](const echo::Result<std::vector<echo::CompiledScript>>& out) {
            std::vector<echo::UncheckedPart> all;
            if (out.has_value()) {
                for (const echo::CompiledScript& s : out.value()) all.insert(all.end(), s.unchecked.begin(), s.unchecked.end());
            }
            return all;
        };
        const echo::Result<std::vector<echo::CompiledScript>> built = echo::compile_scripts(in);
        if (!built.has_value()) print(built.diagnostics());
        const std::vector<echo::UncheckedPart> got = stamped(built);
        check(built.has_value() && !got.empty() && got == echo::unchecked_parts(in),
              "ProofLedger::none(): the stage stamps every node as unchecked, equal to the preview (" + std::to_string(got.size()) + ")");
        const std::vector<std::string> report = built.has_value() ? echo::script_report_lines(built.value()) : std::vector<std::string>{};
        const auto heads = std::ranges::count_if(report, [](const std::string& l) { return l.starts_with("scripts: ") && l.find(" tier=unchecked parts=") != std::string::npos; });
        const auto parts = std::ranges::count_if(report, [](const std::string& l) { return l.starts_with("  unchecked: node "); });
        check(built.has_value() && static_cast<std::size_t>(heads) == built.value().size() && static_cast<std::size_t>(parts) == got.size(),
              "the export report has a tier line per module and a line per unchecked part");
        in.mutant = echo::detail::ScriptStageMutant::DropsUnchecked;
        check(stamped(echo::compile_scripts(in)).empty(), "must-fail stage_drops_unchecked: the mutant stage ships its modules without the list");
        in.mutant = {};
        in.proof = [](const es::AuthoredGraph&, const es::GeneratedModule&) { return std::vector<echo::ScriptProofGap>{}; };
        const echo::Result<std::vector<echo::CompiledScript>> proven = echo::compile_scripts(in);
        check(proven.has_value() && stamped(proven).empty() && echo::unchecked_parts(in).empty() &&
                  std::ranges::all_of(echo::script_report_lines(proven.value()), [](const std::string& l) { return l.find("tier=proven-parts parts=0") != std::string::npos; }),
              "control: a fixture ledger proving every key ships no unchecked part and reports tier=proven-parts");
        in.proof = [](const es::AuthoredGraph& g, const es::GeneratedModule&) {
            std::vector<echo::ScriptProofGap> gaps;
            for (const es::GraphNode& n : g.nodes) {
                if (n.type == g.nodes.front().type) gaps.push_back({n.id, "node:" + n.type, "no_proof"});
            }
            gaps.push_back({0, "script:threads", "stale"});
            return gaps;
        };
        const std::vector<echo::UncheckedPart> fixture = stamped(echo::compile_scripts(in));
        check(!fixture.empty() && fixture.size() < got.size() && fixture == echo::unchecked_parts(in) &&
                  std::ranges::all_of(fixture, [](const echo::UncheckedPart& p) { return p.node == 0 ? p.type == "script" && p.why == "stale" : p.why == "no_proof" && p.keys.size() == 1; }),
              "a fixture ledger: the stage and the preview list the same unproven nodes, with keys and why");
    }
    echo::u64 compiles = 0;
    double    secs = 0;
    auto cold = export_scripts("cold export", cache, compiles, secs);
    check(cold.has_value() && cold.value().size() == kGraphs && compiles == kGraphs,
          "MEASURE cold export of " + std::to_string(kGraphs) + " graphs: " + std::to_string(compiles) + " compiles, " + fixed(secs) +
              " s with " + std::to_string(cache.workers()) + " workers");
    auto warm = export_scripts("warm export", cache, compiles, secs);
    bool identical = cold.has_value() && warm.has_value() && warm.value().size() == cold.value().size();
    for (std::size_t i = 0; identical && i < warm.value().size(); ++i) identical = warm.value()[i].dll == cold.value()[i].dll;
    check(warm.has_value() && compiles == 0 && identical,
          "MEASURE warm export: " + std::to_string(compiles) + " compiles, byte-identical modules, " + fixed(secs * 1000) + " ms");

    {
        // I8 runs on every module an export ships, and fails closed: a checker that is missing, crashes,
        // hangs, or exits 0 without its pass line for this module refuses the export.
        std::size_t recorded = 0;
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(scratch / "store")) {
            if (e.path().extension() != ".ok") continue;
            const std::vector<echo::u8> ok = read_file(e.path());
            recorded += std::string(ok.begin(), ok.end()).find("hostcheck=pass") != std::string::npos;
        }
        check(recorded == kGraphs, "the export ran the I8 host check: " + std::to_string(recorded) + " of " + std::to_string(kGraphs) +
                                       " modules recorded a pass");

        wchar_t self[MAX_PATH];
        const fs::path fault = fs::path(std::wstring(self, GetModuleFileNameW(nullptr, self, MAX_PATH))).parent_path() / "script_check_fault.exe";
        es::ScriptDllCache unchecked(cache_options(scratch / "store_hostcheck"));
        const auto export_with = [&](const std::string& mode) {
            const fs::path dir = scratch / "checkers" / mode;
            fs::create_directories(dir);
            const fs::path checker = dir / "script_check.exe";
            if (mode != "missing") fs::copy_file(fault, checker, fs::copy_options::overwrite_existing);
            echo::ScriptStageInput in = stage_input(&unchecked);
            in.host_check = [checker](const fs::path& dll, std::span<const std::string> types) {
                return es::run_script_check(checker, dll, types, std::chrono::milliseconds(1500));
            };
            return echo::compile_scripts(in);
        };
        const auto refuses = [&](const std::string& mode, std::string_view says) {
            const echo::Result<std::vector<echo::CompiledScript>> out = export_with(mode);
            const bool hit = !out.has_value() && std::ranges::any_of(out.diagnostics(), [&](const echo::Diagnostic& d) {
                return d.code == "SCR.EXPORT.HOST_CHECK" && d.message.find(says) != std::string::npos;
            });
            if (!hit) print(out.diagnostics());
            check(hit, "must-fail: a host checker that is " + mode + " refuses the export (SCR.EXPORT.HOST_CHECK: \"" + std::string(says) + "\")");
        };
        refuses("missing", "is missing");
        refuses("crash", "exit code 0xC0000005 before reporting");
        refuses("hang", "timeout");
        refuses("silent", "without the checker reporting a pass");
        refuses("other_dll", "without the checker reporting a pass");
        const echo::Result<std::vector<echo::CompiledScript>> passed = export_with("pass");
        if (!passed.has_value()) print(passed.diagnostics());
        check(passed.has_value() && passed.value().size() == kGraphs,
              "control: the same export through a checker that reports this module's pass ships all " + std::to_string(kGraphs));
    }

    {
        es::ScriptDllCache serial(cache_options(scratch / "store_serial", 1));
        auto one_worker = export_scripts("cold export, one worker", serial, compiles, secs);
        check(one_worker.has_value() && compiles == kGraphs,
              "MEASURE the same cold export with 1 worker: " + std::to_string(compiles) + " compiles, " + fixed(secs) + " s");
    }

    check(commit(session, "g0", *delay_graph(cat, 9.0f)), "edit g0");
    auto one = export_scripts("one-edit export", cache, compiles, secs);
    check(one.has_value() && compiles == 1, "one graph edited: exactly " + std::to_string(compiles) + " compile (want 1), " + fixed(secs) + " s");

    // ── A changed input misses ─────────────────────────────────────────────────────────────────────
    const std::string tu0 = *tu_of(*session.graphs()->get("g1"), "g1");
    const std::string recipe = es::script_build_recipe();
    const std::string base = es::script_dll_digest(tu0, msvc.version, recipe, "a.dll");
    check(es::script_dll_digest(tu0 + " ", msvc.version, recipe, "a.dll") != base &&
              es::script_dll_digest(tu0, msvc.version + "1", recipe, "a.dll") != base &&
              es::script_dll_digest(tu0, msvc.version, recipe + " /Od", "a.dll") != base &&
              es::script_dll_digest(tu0, msvc.version, recipe, "b.dll") != base &&
              es::script_dll_digest(tu0, msvc.version, recipe, "a.dll") == base,
          "the digest changes with the TU, the toolset id, the build recipe and the file name, and only with them");
    const std::string bare_cpp = es::generate(*session.graphs()->get("g1"), cat, session.document(),
                                              echo::keys::map_scoped(map, "g1").value().name).value().cpp;
    check(es::script_dll_digest(bare_cpp, msvc.version, recipe, "a.dll") != base,
          "the key hashes the compiled TU (marker and prelude), not the bare generated C++");
    {
        es::MsvcToolset other = msvc;
        other.version += ".1";
        const auto asset = echo::keys::map_scoped(map, "g1").value();
        const echo::u64 before = es::script_compiler_invocations();
        es::ScriptDllCache::Built rebuilt = cache.get_or_build(cache.key(tu0, other, asset), tu0);
        check(rebuilt.has_value() && es::script_compiler_invocations() - before == 1, "toolset id changed -> miss (one compile)");
    }

    // ── A truncated entry is rebuilt, never returned ──────────────────────────────────────────────
    {
        const auto asset = echo::keys::map_scoped(map, "g2").value();
        const std::string tu = *tu_of(*session.graphs()->get("g2"), "g2");
        const es::ScriptDllKey key = cache.key(tu, msvc, asset);
        const std::vector<echo::u8> whole = read_file(cache.dll_path(key));
        fs::resize_file(cache.dll_path(key), whole.size() / 2, ec);
        const echo::u64 before = es::script_compiler_invocations();
        es::ScriptDllCache::Built again = cache.get_or_build(key, tu);
        check(!whole.empty() && again.has_value() && again.value() == whole && es::script_compiler_invocations() - before == 1,
              "truncated cached DLL -> rebuilt (one compile), the full module returned");
    }

    // ── An export during a pre-build of the same graph shares its compile ─────────────────────────
    {
        check(commit(session, "g3", *delay_graph(cat, 33.0f)), "edit g3");
        const echo::u64 before = es::script_compiler_invocations();
        auto pre = echo::prebuild_script(stage_input(&cache), msvc, "g3");
        auto during = echo::compile_scripts(stage_input(&cache));
        check(pre.has_value() && during.has_value(), "pre-build and export both succeed");
        const bool same = pre.has_value() && during.has_value() &&
                          std::ranges::any_of(during.value(), [&](const echo::CompiledScript& s) {
                              return s.graph == "g3" && pre.value().get().has_value() && s.dll == pre.value().get().value();
                          });
        check(same && es::script_compiler_invocations() - before == 1,
              "export during a pre-build of the same graph: one compile, the same module (" +
                  std::to_string(es::script_compiler_invocations() - before) + " compiles)");
    }

    // ── An edit during a pre-build cannot change the TU being compiled ────────────────────────────
    {
        es::ScriptDllCache one_worker(cache_options(scratch / "store_snapshot", 1));
        const auto filler_asset = echo::keys::map_scoped(map, "filler").value();
        const std::string filler_tu = *tu_of(*delay_graph(cat, 77.0f), "filler");
        auto filler = one_worker.submit(one_worker.key(filler_tu, msvc, filler_asset), filler_tu);   // holds the worker
        check(commit(session, "g4", *delay_graph(cat, 44.0f)), "edit g4 before its pre-build");
        const std::string before_edit = es::generate(*session.graphs()->get("g4"), cat, session.document(),
                                                     echo::keys::map_scoped(map, "g4").value().name).value().cpp;
        auto pre = echo::prebuild_script(stage_input(&one_worker), msvc, "g4");
        check(commit(session, "g4", *delay_graph(cat, 45.0f)), "edit g4 while its pre-build waits for the worker");
        const bool queued = filler.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
        const es::ScriptDllCache::Built& built = pre.value().get();
        const std::optional<echo::u64> embedded = built.has_value() ? echo::embedded_source_hash(built.value()) : std::nullopt;
        check(queued && embedded == echo::script_source_hash(before_edit),
              "a document edit during a pre-build: the module carries the pre-edit TU's source hash");
        if (built.has_value()) {
            // The export ships every attached graph; g4's module is the pre-edit one, the rest current.
            std::vector<echo::CompiledScript> shipped;
            for (const std::string& name : names) {
                std::vector<echo::u8> dll = built.value();
                if (name != "g4") {
                    auto current = echo::prebuild_script(stage_input(&cache), msvc, name);
                    dll = current.has_value() && current.value().get().has_value() ? current.value().get().value() : std::vector<echo::u8>{};
                }
                shipped.push_back({name, static_cast<echo::u64>(echo::keys::map_scoped(map, name).value().hash), std::move(dll)});
            }
            const echo::Status verdict = echo::verify_compiled_scripts(stage_input(&cache), shipped);
            const auto codes = verdict.diagnostics();
            check(codes.size() == 1 && codes.front().code == "SCR.EXPORT.SCRIPT_STALE" && codes.front().message.find("'g4'") != std::string::npos,
                  "SCR.EXPORT.SCRIPT_STALE still fires on g4's pre-edit module, and only there");
        }
    }

    // ── Two caches on one store (two editors) compile a key once: the per-DLL lock ────────────────
    {
        es::ScriptDllCache first(cache_options(scratch / "store_shared", 1));
        es::ScriptDllCache second(cache_options(scratch / "store_shared", 1));
        const auto asset = echo::keys::map_scoped(map, "contended").value();
        const std::string tu = *tu_of(*delay_graph(cat, 55.0f), "contended");
        const echo::u64 before = es::script_compiler_invocations();
        auto a = first.submit(first.key(tu, msvc, asset), tu);
        auto b = second.submit(second.key(tu, msvc, asset), tu);
        const bool both = a.get().has_value() && b.get().has_value();
        const echo::u64 compiled = es::script_compiler_invocations() - before;
        check(both && a.get().value() == b.get().value() && es::pe_validate(a.get().value(), "contended").ok() && compiled == 1,
              "two caches building one key at once: " + std::to_string(compiled) + " compile(s) (want 1), one valid module");
        std::size_t leftovers = 0;
        for (const fs::directory_entry& e : fs::directory_iterator(scratch / "store_shared" / "tmp", ec)) leftovers += e.exists();
        check(leftovers == 0, "no temp build dirs left behind");
    }

    // ── Eviction: LRU by .ok mtime, a hit refreshes, a locked entry stays, the store ends under its cap ──
    {
        const fs::path root = scratch / "store_evict";
        fs::create_directories(root, ec);
        const auto asset = echo::keys::map_scoped(map, "g1").value();
        const std::string tu = *tu_of(*session.graphs()->get("g1"), "g1");
        const es::ScriptDllKey real = cache.key(tu, msvc, asset);
        const fs::path real_ok = scratch / "store" / (real.digest + ".ok");
        const echo::u64 entry_bytes = fs::file_size(cache.dll_path(real)) + fs::file_size(real_ok);
        const auto now = fs::file_time_type::clock::now();
        std::vector<std::string> stems;
        for (int i = 0; i < 6; ++i) {   // e0 oldest .. e5 newest
            const std::string stem = "e" + std::to_string(i) + std::string(62, '0');
            fs::copy_file(cache.dll_path(real), root / (stem + ".dll"), ec);
            fs::copy_file(real_ok, root / (stem + ".ok"), ec);
            fs::last_write_time(root / (stem + ".ok"), now - std::chrono::minutes(60 - i), ec);
            stems.push_back(stem);
        }
        es::ScriptDllCache evicting({root, 4 * entry_bytes, 1, mutant});
        es::ScriptDllKey oldest = real;
        oldest.digest = stems[0];
        const echo::u64 before = es::script_compiler_invocations();
        check(evicting.get_or_build(oldest, tu).has_value() && es::script_compiler_invocations() == before, "e0 is a hit");
        const HANDLE held = CreateFileW((root / (stems[1] + ".lock")).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        evicting.trim();
        CloseHandle(held);
        const auto kept = [&] {
            std::string bits;
            for (const std::string& stem : stems) bits += fs::exists(root / (stem + ".ok")) && fs::exists(root / (stem + ".dll")) ? '1' : '0';
            return bits;
        };
        const std::string after = kept();
        check(after == "110011" && evicting.store_bytes() <= 4 * entry_bytes,
              "trim to a 4-entry cap evicts e2 and e3, the oldest unlocked; keeps the just-hit e0 and the locked e1 (kept e0..e5 " +
                  after + ", " + std::to_string(evicting.store_bytes()) + " of " + std::to_string(4 * entry_bytes) + " bytes)");
    }

    std::printf("%s: %d failure(s)\n", failures == 0 ? "OK" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
