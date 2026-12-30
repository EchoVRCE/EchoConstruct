// quest_script_step_tests <scratch> [--mutant missing-ndk-silent | port-witness-off | missing-ndk-stops]
//
// The Quest script step (QUEST_EXPORT_DESIGN §4 C4) on two fixture graphs, with no NDK and with a stand-in NDK whose
// builds a fake .so cache answers (the real NDK build needs a PC with the NDK, as Q7):
//   - no NDK: one QS.F4.SCRIPT_DROPPED per script, no module, the step still succeeds;
//   - stand-in NDK: one wrapped module per script, unwrap gives the built .so and the module id, one
//     QS.F4.SCRIPT_MODULE per script, and QS.F4.PORT_UNWITNESSED for exactly the port the witness set lacks;
//   - Plan mode decides without building; a stale PC module, a module no graph builds, a missing stage and a
//     cancel each give their outcome.
// Each --mutant disables one rule, so the check named for it must print FAIL.

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/so_cache.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;
namespace es = echo::script;
namespace eq = echo::quest;

namespace {

int g_failed = 0;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

template <class T>
void put(std::vector<u8>& b, std::size_t at, T v) {
    if (b.size() < at + sizeof v) b.resize(at + sizeof v);
    std::memcpy(b.data() + at, &v, sizeof v);
}

// The smallest module elf_validate accepts (quest_script_main.cpp's fixture): one exported `setup_bindings` in
// .text, DT_NEEDED libc.so.
std::vector<u8> fixture_elf() {
    std::vector<u8> b(64);
    const std::size_t text_off = b.size();
    put<u32>(b, text_off, 0xD65F03C0);   // ret
    b.resize(72);
    const std::string strings = std::string("\0setup_bindings\0libc.so\0", 24);
    const std::size_t str_off = b.size();
    b.insert(b.end(), strings.begin(), strings.end());
    const std::size_t sym_off = b.size();
    b.resize(b.size() + 24);
    put<u32>(b, b.size(), 1);
    put<u8>(b, sym_off + 28, 0x12);   // STB_GLOBAL, STT_FUNC
    put<u16>(b, sym_off + 30, 1);
    put<u64>(b, sym_off + 32, 0x1000);
    put<u64>(b, sym_off + 40, 4);
    const std::size_t dyn_off = b.size();
    put<u64>(b, dyn_off, 1);   // DT_NEEDED
    put<u64>(b, dyn_off + 8, 16);
    put<u64>(b, dyn_off + 16, 0);
    put<u64>(b, dyn_off + 24, 0);
    const std::size_t sh_off = b.size();
    const auto section = [&](u32 type, u64 flags, u64 addr, std::size_t off, std::size_t size, u32 link) {
        const std::size_t at = b.size();
        b.resize(at + 64);
        put<u32>(b, at + 4, type);
        put<u64>(b, at + 8, flags);
        put<u64>(b, at + 16, addr);
        put<u64>(b, at + 24, off);
        put<u64>(b, at + 32, size);
        put<u32>(b, at + 40, link);
    };
    section(0, 0, 0, 0, 0, 0);
    section(1, 0x6, 0x1000, text_off, 4, 0);
    section(3, 0x2, 0, str_off, strings.size(), 0);
    section(11, 0x2, 0, sym_off, 48, 2);
    section(6, 0x3, 0, dyn_off, 32, 2);
    std::memcpy(b.data(), "\x7f" "ELF", 4);
    b[4] = 2;
    b[5] = 1;
    b[6] = 1;
    put<u16>(b, 16, 3);
    put<u16>(b, 18, 183);
    put<u32>(b, 20, 1);
    put<u64>(b, 0x28, sh_off);
    put<u16>(b, 0x34, 64);
    put<u16>(b, 0x3a, 64);
    put<u16>(b, 0x3c, 5);
    return b;
}

bool write_bytes(const fs::path& p, std::span<const u8> bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

std::optional<es::AuthoredGraph> edited(const es::Edit& e) {
    if (!e.graph) std::printf("       refused: %s\n", e.refusal.c_str());
    return e.graph;
}

// OnStart -> Delay(seconds) -> Debug Print. `seconds` makes each graph's TU distinct.
std::optional<es::AuthoredGraph> delay_graph(const es::NodeCatalog& cat, float seconds) {
    es::AuthoredGraph g;
    g.nodes.push_back({1, std::string(es::kOnStartType), 0, 0, {}});
    std::optional<es::AuthoredGraph> step = edited(es::add_node(g, cat, "DelayNode", 200, 0));
    if (step) step = edited(es::set_literal(*step, cat, 2, "time", {es::PinType::Real, std::bit_cast<u32>(seconds), {}}));
    if (step) step = edited(es::add_node(*step, cat, "DebugPrintNode", 400, 0));
    if (step) step = edited(es::set_literal(*step, cat, 3, "message", {es::PinType::FixedText, 0, "QUESTX-P4"}));
    if (step) step = edited(es::connect_exec(*step, cat, 1, 0, 2));
    if (step) step = edited(es::connect_exec(*step, cat, 2, 0, 3));
    return step;
}

// The PC side of a graph as the script stage leaves it: the DLL only matters here for its source marker.
std::vector<u8> pc_dll_marked(u64 source_hash) {
    char marker[64];
    std::snprintf(marker, sizeof marker, "MZ....EMK2-GRAPH-SOURCE:%016llx", static_cast<unsigned long long>(source_hash));
    return std::vector<u8>(marker, marker + std::strlen(marker));
}

std::size_t count_rule(const eq::ConversionReport& r, std::string_view rule) {
    return static_cast<std::size_t>(std::ranges::count(r.entries(), rule, &eq::ConversionEntry::rule));
}

const eq::ConversionEntry* entry_for(const eq::ConversionReport& r, std::string_view rule, u64 asset) {
    for (const eq::ConversionEntry& e : r.entries()) {
        if (e.rule == rule && e.name == asset) return &e;
    }
    return nullptr;
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code) {
    return std::ranges::any_of(diags, [&](const Diagnostic& d) { return d.code == code; });
}

eq::detail::ScriptStepMutant parse_mutant(std::string_view arm) {
    using M = eq::detail::ScriptStepMutant;
    if (arm == "missing-ndk-silent") return M::MissingNdkSilent;
    if (arm == "port-witness-off") return M::PortWitnessOff;
    if (arm == "missing-ndk-stops") return M::MissingNdkStops;
    std::printf("unknown mutant '%s'\n", std::string(arm).c_str());
    std::exit(2);
}

struct Fixture {
    std::string              name;
    u64                      asset{};
    u64                      source_hash{};
    std::vector<std::string> types;
};

}  // namespace

int main(int argc, char** argv) {
    // Started by its own build step as the slow compiler.
    if (argc > 1 && std::string_view(argv[1]).starts_with("--target=")) {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    const char* const kUsage = "usage: quest_script_step_tests <scratch> [--mutant <arm>]";
    if (argc != 2 && !(argc == 4 && std::string_view(argv[2]) == "--mutant")) {
        std::printf("%s\n", kUsage);
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path scratch = argv[1];
    const fs::path source = ECHO_SOURCE_DIR;
    const eq::detail::ScriptStepMutant mutant = argc == 4 ? parse_mutant(argv[3]) : eq::detail::ScriptStepMutant::None;
    if (!echo::test::claim_scratch(scratch, {source})) return 2;
    std::printf("QUEST-P4 SCRIPT STEP\n");
    // "No NDK" must mean none: this machine's own Android tools, and the editor's copy, stay out of the test.
    const fs::path local = fs::absolute(scratch) / "local";
    _wputenv_s(L"LOCALAPPDATA", local.c_str());
    _wputenv_s(L"ECHO_APP_DATA", L"");
    // The last three lead to the NDK a Unity editor brings.
    for (const wchar_t* name : {L"ANDROID_NDK_ROOT", L"ANDROID_NDK_HOME", L"ANDROID_NDK", L"ANDROID_HOME", L"ANDROID_SDK_ROOT",
                                L"APPDATA", L"ProgramFiles", L"ProgramW6432"})
        _wputenv_s(name, L"");

    auto loaded = es::NodeCatalog::load(source / "tools" / "script-harness" / "catalog", source / "data" / "script_exit_pins.tsv");
    check(loaded.has_value(), "the node catalogue loads");
    if (!loaded.has_value()) return 1;
    const es::NodeCatalog& cat = loaded.value();

    const std::string map = "questx_fixture";
    model::Document   doc;
    es::GraphStore    store;
    std::vector<Fixture>             fixtures;
    std::vector<CompiledScript>      compiled;
    for (const auto& [name, seconds] : {std::pair{"door", 1.0f}, std::pair{"lift", 2.0f}}) {
        const std::optional<es::AuthoredGraph> g = delay_graph(cat, seconds);
        Result<keys::MapScopedKey> key = keys::map_scoped(map, name);
        check(g && key.has_value(), std::string("authored ") + name);
        if (!g || !key.has_value()) return 1;
        Result<es::GeneratedModule> gen = es::generate(*g, cat, doc, key.value().name);
        check(gen.has_value(), std::string("the PC generator builds ") + name);
        if (!gen.has_value()) return 1;
        store.set(name, std::make_shared<const es::AuthoredGraph>(*g));
        const u64 asset = static_cast<u64>(key.value().hash), hash = script_source_hash(gen.value().cpp);
        fixtures.push_back({name, asset, hash, gen.value().types});
        compiled.push_back({name, asset, pc_dll_marked(hash), {}, 0});
    }

    // The witness set: every port the fixture binds except the first port of the first bound class.
    eq::QuestExportContext ctx;
    std::string            missing_port;
    for (const std::string& t : fixtures.front().types) {
        const auto s = cat.schema().find(t);
        if (s == cat.schema().end() || s->second.unbound || s->second.ports.empty()) continue;
        std::vector<std::string>& names = ctx.quest_ports[s->second.typehash];
        for (const es::PortSpec& p : s->second.ports) {
            if (missing_port.empty()) {
                missing_port = t + "." + p.name;
                continue;
            }
            names.push_back(p.name);
        }
    }
    check(!missing_port.empty(), "the fixture binds at least one port (" + missing_port + ")");

    ScriptStageInput stage;
    stage.document = &doc;
    stage.graphs = &store;
    stage.catalog = &cat;
    stage.map_name = map;

    // A stand-in NDK: find_ndk_toolset only needs the clang++ path and source.properties; the fake cache never runs it.
    const fs::path ndk = scratch / "ndk";
    const std::string revision = "Pkg.Revision = 27.2.12479018\n";
    write_bytes(ndk / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "clang++.exe", {});
    write_bytes(ndk / "source.properties", std::span(reinterpret_cast<const u8*>(revision.data()), revision.size()));
    const std::vector<u8> elf = fixture_elf();
    std::atomic<int>      builds{0};
    es::ScriptSoCache::Options so_options;
    so_options.root = scratch / "so_cache";
    so_options.builder = [&](const es::ScriptSoKey& key, std::string_view, const fs::path& work) -> Result<fs::path> {
        ++builds;
        const fs::path so = work / es::script_so_file_name(key.asset.hash);
        if (!write_bytes(so, elf)) return std::vector{Diagnostic{Severity::Blocking, "SCR.BUILD.FAKE_IO", "write", key.asset.name, {}}};
        return so;
    };
    es::ScriptSoCache cache(so_options);

    eq::QuestScriptOptions base;
    base.stage = &stage;
    base.cache = &cache;
    base.mutant = mutant;

    {
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = scratch / "no-ndk-here";
        eq::ConversionReport report;
        auto out = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        // The rule: automatic conversion with replacements and a report, never refusal.
        bool dropped = out.has_value() && out.value().empty() && count_rule(report, "QS.F4.SCRIPT_DROPPED") == compiled.size();
        for (const Fixture& f : fixtures) {
            const eq::ConversionEntry* e = entry_for(report, "QS.F4.SCRIPT_DROPPED", f.asset);
            dropped = dropped && e != nullptr && e->original == f.name && e->reason.find("SCR.TOOLCHAIN.NDK_MISSING") != std::string::npos &&
                      e->reason.find("Custom scripts on Quest need the Android build tools") != std::string::npos;
        }
        check(dropped, "missing-ndk-silent missing-ndk-stops: no NDK, export: the Quest level is still written with one "
                       "QS.F4.SCRIPT_DROPPED per script offering the Android build tools, never a stop");
        check(builds == 0, "no NDK: nothing is built");

        opt.mode = eq::EmitMode::Plan;
        eq::ConversionReport plan;
        auto planned = eq::build_quest_scripts(compiled, store, ctx, opt, plan);
        check(planned.has_value() && planned.value().empty(), "no NDK, plan: the plan still succeeds and lists no module");
        bool each = count_rule(plan, "QS.F4.SCRIPT_DROPPED") == compiled.size();
        for (const Fixture& f : fixtures) {
            const eq::ConversionEntry* e = entry_for(plan, "QS.F4.SCRIPT_DROPPED", f.asset);
            each = each && e != nullptr && e->type == es::kScriptResourceType && e->original == f.name &&
                   e->reason.find("SCR.TOOLCHAIN.NDK_MISSING") != std::string::npos;
        }
        check(each, "missing-ndk-silent: no NDK, plan: one QS.F4.SCRIPT_DROPPED per script, naming the Android build tools");

        // A stale folder handed in (ANDROID_NDK_ROOT pointing nowhere) must not hide the editor's own copy.
        const fs::path    own = es::android_tools_home() / "r-test";
        const std::string marker = std::string(es::kAndroidToolsMarkerText) + "\n";
        write_bytes(own / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "clang++.exe", {});
        write_bytes(own / "source.properties", std::span(reinterpret_cast<const u8*>(revision.data()), revision.size()));
        write_bytes(own / es::kAndroidToolsMarker, std::span(reinterpret_cast<const u8*>(marker.data()), marker.size()));
        eq::ConversionReport healed;
        auto with_own = eq::build_quest_scripts(compiled, store, ctx, opt, healed);
        check(with_own.has_value() && count_rule(healed, "QS.F4.SCRIPT_DROPPED") == 0,
              "a stale NDK folder falls back to the editor's own copy: no script is dropped");
        std::error_code ec;
        fs::remove_all(own, ec);
    }

    {
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = ndk;
        opt.mode = eq::EmitMode::Plan;
        eq::ConversionReport report;
        auto out = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(out.has_value() && out.value().empty() && builds == 0, "Plan mode decides without building");
        check(count_rule(report, "QS.F4.SCRIPT_MODULE") == compiled.size(), "Plan mode predicts one module per script");
    }

    {
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = ndk;
        eq::ConversionReport report;
        auto out = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(out.has_value() && out.value().size() == compiled.size(), "stand-in NDK: one module per script");
        bool round_trip = out.has_value() && out.value().size() == compiled.size();
        for (std::size_t i = 0; round_trip && i < fixtures.size(); ++i) {
            const eq::QuestScriptModule& m = out.value()[i];
            const auto unwrapped = es::unwrap_quest_script(m.resource, fixtures[i].name);
            es::ScriptModuleId id{};
            std::memcpy(id.data(), &fixtures[i].asset, 8);
            std::memcpy(id.data() + 8, &fixtures[i].source_hash, 8);
            round_trip = m.asset == fixtures[i].asset && unwrapped.has_value() && unwrapped.value().elf == elf &&
                         unwrapped.value().id == id;
        }
        check(round_trip, "wrap/unwrap: each module unwraps to the built .so under {asset, source hash}");
        check(count_rule(report, "QS.F4.SCRIPT_MODULE") == compiled.size() && count_rule(report, "QS.F4.SCRIPT_DROPPED") == 0,
              "one QS.F4.SCRIPT_MODULE per script and no drop");
        bool witnessed = count_rule(report, "QS.F4.PORT_UNWITNESSED") == compiled.size();
        for (const Fixture& f : fixtures) {
            const eq::ConversionEntry* e = entry_for(report, "QS.F4.PORT_UNWITNESSED", f.asset);
            witnessed = witnessed && e != nullptr && e->replacement == missing_port && e->unverified;
        }
        check(witnessed, "port-witness-off: the one port no Quest module binds (" + missing_port + ") is reported per script");
        const int after_first = builds;
        eq::ConversionReport again;
        auto warm = eq::build_quest_scripts(compiled, store, ctx, opt, again);
        check(warm.has_value() && warm.value().size() == compiled.size() && builds == after_first,
              "a second export takes every module from the cache");
    }

    {
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = ndk;
        std::vector<CompiledScript> stale = {compiled.front()};
        stale.front().dll = pc_dll_marked(fixtures.front().source_hash ^ 1);
        stale.push_back({"button/00000000000000aa/00000000000000bb", 0x00000000000000ccull, {1, 2, 3}, {}, 0});
        eq::ConversionReport report;
        auto out = eq::build_quest_scripts(stale, store, ctx, opt, report);
        const eq::ConversionEntry* old = entry_for(report, "QS.F4.SCRIPT_DROPPED", fixtures.front().asset);
        const eq::ConversionEntry* button = entry_for(report, "QS.F4.SCRIPT_DROPPED", 0xcc);
        check(out.has_value() && out.value().empty() && old != nullptr && old->reason.find("another edit") != std::string::npos,
              "a PC module built from another edit of the graph is dropped with that reason");
        check(button != nullptr && button->reason.find("screen button") != std::string::npos,
              "a module no graph builds and Quest does not hold is dropped with its reason");
    }

    {
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = ndk;
        opt.stage = nullptr;
        eq::ConversionReport report;
        auto out = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(!out.has_value() && has_code(out.diagnostics(), "QUEST.SCRIPT.NO_STAGE"), "authored scripts without the stage refuse");

        std::atomic<bool> cancel{true};
        opt = base;
        opt.ndk_root = ndk;
        opt.cancel = &cancel;
        auto stopped = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(!stopped.has_value() && has_code(stopped.diagnostics(), eq::kEmitCancelled), "a cancel stops the step");
    }

    {
        // A compiler that never gets done: the map must not come out finished without its script.
        std::chrono::seconds       limit{1};
        es::ScriptSoCache::Options slow_options;
        slow_options.root = scratch / "slow_cache";
        slow_options.builder = [&](const es::ScriptSoKey& key, std::string_view tu, const fs::path& work) -> Result<fs::path> {
            wchar_t self[MAX_PATH]{};
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            es::NdkToolset slow = key.toolset;
            slow.clangxx = self;
            slow.time_limit = limit;
            const Result<es::BuiltScriptSo> built = es::build_script_so(slow, tu, key.asset, work);
            if (!built.has_value()) return std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end());
            return built.value().so;
        };
        es::ScriptSoCache      slow_cache(slow_options);
        std::atomic<bool>      cancel{false};
        eq::QuestScriptOptions opt = base;
        opt.ndk_root = ndk;
        opt.cache = &slow_cache;
        opt.cancel = &cancel;
        eq::ConversionReport report;
        const auto           late = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(!late.has_value() && late.diagnostics().size() == compiled.size() && es::script_ran_out_of_time(late.diagnostics()) &&
                  late.diagnostics().front().subject == fixtures.front().name && count_rule(report, "QS.F4.SCRIPT_DROPPED") == 0,
              "a compiler stopped by the time limit refuses the export and names each script; none is left out in silence");

        limit = std::chrono::seconds(40);
        std::jthread press([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            cancel = true;
        });
        const auto started = std::chrono::steady_clock::now();
        const auto stopped = eq::build_quest_scripts(compiled, store, ctx, opt, report);
        check(!stopped.has_value() && has_code(stopped.diagnostics(), eq::kEmitCancelled) &&
                  std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
              "Cancel ends every running compiler at once");
    }

    std::printf("%s (%d failed)\n", g_failed == 0 ? "ALL PASS" : "FAILED", g_failed);
    echo::test::release_scratch(scratch);
    return g_failed == 0 ? 0 : 1;
}
