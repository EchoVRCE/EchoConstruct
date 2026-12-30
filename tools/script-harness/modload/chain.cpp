// `mod_load --chain`: a shipped script lifted, generated, built through the SC6 cache, passed through the
// export's host check, then driven beside the shipped module under the same scenarios (SC4L).
//
// Each drive runs in a child `mod_load --drive`, so a fault in either module ends that child, not the
// comparison. The two children print the same instrument's lines: node entries with their pushed ports,
// prints, delivered events, the dormant frame, and the graph variables after start, after every frame
// that received an event and at the end. Those lines must be identical, and stock must pass the
// scenario's own expectations, so a scenario that never reaches what it names cannot pass as equal.
// Both children run with --per-class-offsets (a rules script binds more ports than one node buffer holds
// at module-wide offsets) and --net-vars, the engine's net variable store, which a rules script both
// writes and polls to step its round state.

#include "harness.hpp"

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/dll_cache.hpp>
#include <echo/scripting/host_check.hpp>

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <vector>
#include "../../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

std::string hex16(echo::u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

void append_argument(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd += L' ';
    cmd += L'"';
    for (const wchar_t c : arg) {
        if (c == L'"') cmd += L'\\';
        cmd += c;
    }
    cmd += L'"';
}

}  // namespace

// This executable run with `args`, its output written to `log`. nullopt when it could not start or ran
// past the timeout (and was killed); otherwise its exit code.
std::optional<DWORD> run_self(const std::vector<std::wstring>& args, const fs::path& log, DWORD timeout_ms) {
    wchar_t self[MAX_PATH];
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return std::nullopt;
    std::wstring cmd;
    append_argument(cmd, self);
    for (const std::wstring& a : args) append_argument(cmd, a);
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return std::nullopt;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(self, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(out);
    if (!started) return std::nullopt;
    std::optional<DWORD> code;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) {
        DWORD c = 0;
        GetExitCodeProcess(pi.hProcess, &c);
        code = c;
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

DriveLog read_drive_log(const fs::path& log) {
    DriveLog d;
    std::ifstream in(log);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("TRACE ")) {
            ++d.traces;
        } else if (line.starts_with("VARS ")) {
            ++d.snapshots;
        } else if (line.starts_with("frames=")) {
            line = line.substr(0, line.find(" wall="));   // the only line that holds wall-clock time
        } else if (line.starts_with("DRIVE ")) {
            d.verdict = line;
            continue;
        } else if (!line.starts_with("  frame ")) {
            continue;
        }
        d.behaviour.push_back(line);
    }
    return d;
}

namespace {

int usage() {
    std::printf("usage: mod_load --chain <corpus> <recon> <catalog-dir> <work-dir> <asset hex> [--flip <node hex>]\n"
                "                [--mutate slot50] [--timeout-ms N] <scenario.scn>...\n"
                "  --flip: the exits of that branch (or exit stub) swapped before generation, the must-fail that\n"
                "  shows a scenario can tell a wrong module from stock. --mutate slot50: the host check's must-fail.\n");
    return 64;
}

}  // namespace

int run_chain(int argc, char** argv) {
    if (argc < 8) return usage();
    if (!echo::test::positional_paths_ok(argc, argv, 2, 4, "")) return usage();
    const fs::path corpus = argv[2], recon = argv[3], catalog = argv[4], work = argv[5];
    if (const std::string why = echo::test::scratch_conflict(work, {corpus, recon, catalog}); !why.empty()) {
        std::printf("CHAIN FAIL: work folder %s %s; nothing was deleted\n", work.string().c_str(), why.c_str());
        return 1;
    }
    const echo::u64 asset = std::strtoull(argv[6], nullptr, 16);
    echo::u64 flip = 0;
    std::string mutation;
    DWORD timeout_ms = 10000;
    std::vector<fs::path> scenarios;
    for (int i = 7; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--flip" && i + 1 < argc) flip = std::strtoull(argv[++i], nullptr, 16);
        else if (a == "--mutate" && i + 1 < argc && std::string(argv[i + 1]) == "slot50") mutation = argv[++i];
        else if (a == "--timeout-ms" && i + 1 < argc) timeout_ms = static_cast<DWORD>(std::strtoul(argv[++i], nullptr, 10));
        else if (a.starts_with("--")) return usage();
        else scenarios.emplace_back(a);
    }
    if (asset == 0 || scenarios.empty()) return usage();
    const std::string name = hex16(asset);

    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("CHAIN FAIL %s: no script toolset: %s\n", name.c_str(), toolset.diagnostics().front().message.c_str());
        return 1;
    }
    if (!echo::test::claim_scratch(work / "cache", {corpus, recon, catalog})) return 2;   // the miss below must be a miss

    LiftedScript lifted;
    std::string why;
    if (!lift_for_chain(corpus, recon, catalog, work, asset, flip, lifted, why)) {
        std::printf("CHAIN FAIL %s: %s\n", name.c_str(), why.c_str());
        return 1;
    }
    std::printf("CHAIN lift %s: %zu bytes of C++, %zu classes, %zu variables%s\n", name.c_str(), lifted.cpp.size(),
                lifted.types.size(), lifted.variables.size(), flip ? (", exits of " + hex16(flip) + " swapped").c_str() : "");

    std::ofstream(work / "generated.cpp", std::ios::binary) << lifted.cpp;   // what a difference is read against

    // The export's TU, and its test-only slot-50 defect (ScriptStageMutant::StubDebugNames).
    std::string tu = echo::script_build_source(lifted.cpp);
    if (mutation == "slot50") {
        constexpr std::string_view debug_names = "static int script_debug_names(i64 type, char*** names, int* count) {\n";
        const std::size_t at = tu.find(debug_names);
        if (at == std::string::npos) {
            std::printf("CHAIN FAIL %s: --mutate slot50 found no script_debug_names in the module\n", name.c_str());
            return 1;
        }
        tu.insert(at + debug_names.size(), "    if (type != 1) return 0;\n");
    }

    const auto asset_key = echo::keys::map_scoped("sc4l_chain", name);
    const fs::path cache_root = work / "cache";
    es::ScriptDllCache cache({cache_root});
    const es::ScriptDllKey key = cache.key(tu, toolset.value(), asset_key.value());
    {
        const bool cached_before = fs::exists(cache.dll_path(key));
        const auto t0 = std::chrono::steady_clock::now();
        const es::ScriptDllCache::Built built = cache.get_or_build(key, tu);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!built.ok()) {
            std::printf("CHAIN FAIL %s: build %s: %s\n", name.c_str(), built.diagnostics().front().code.c_str(),
                        built.diagnostics().front().message.substr(0, 400).c_str());
            return 1;
        }
        if (cached_before) {
            std::printf("CHAIN FAIL %s: the fresh store already held %s\n", name.c_str(), key.digest.c_str());
            return 1;
        }
        std::printf("CHAIN cache miss %s: built %zu bytes in %.0f ms\n", key.digest.substr(0, 16).c_str(), built.value().size(), ms);
    }
    std::vector<echo::u8> dll_bytes;
    {
        // A second store on the same root with no compiler behind its key: only a hit can answer.
        es::ScriptDllCache again({cache_root});
        es::ScriptDllKey offline = key;
        offline.toolset.bin = work / "no-compiler";
        const es::ScriptDllCache::Built hit = again.get_or_build(offline, tu);
        if (!hit.ok()) {
            std::printf("CHAIN FAIL %s: the second request is not a cache hit: %s\n", name.c_str(),
                        hit.diagnostics().front().message.substr(0, 300).c_str());
            return 1;
        }
        dll_bytes = hit.value();
        std::printf("CHAIN cache hit %s: served with no compiler behind the key\n", key.digest.substr(0, 16).c_str());
    }

    const fs::path dll = cache.dll_path(key);
    if (const echo::Status pe = es::pe_validate(dll_bytes, name); !pe.ok()) {
        std::printf("CHAIN FAIL %s: pe_validate %s\n", name.c_str(), pe.diagnostics().front().message.c_str());
        return 1;
    }
    const echo::Status checked = es::script_host_check(dll, lifted.types);
    if (!checked.ok()) {
        std::printf("HOST-CHECK FAIL %s: %s %s\n", name.c_str(), checked.diagnostics().front().code.c_str(),
                    checked.diagnostics().front().message.c_str());
        return 1;
    }
    if (const echo::Status recorded = cache.record_host_check(key); !recorded.ok() || !cache.host_checked(key)) {
        std::printf("CHAIN FAIL %s: the host check passed but the store did not record it\n", name.c_str());
        return 1;
    }
    std::printf("HOST-CHECK PASS %s (%zu classes)\n", name.c_str(), lifted.types.size());

    const fs::path vars = work / "variables.txt";
    {
        std::ofstream out(vars, std::ios::binary);
        for (const std::string& v : lifted.variables) out << v << '\n';
    }
    int differing = 0;
    for (const fs::path& scn : scenarios) {
        const std::string label = scn.stem().string();
        DriveLog side[2];
        const fs::path modules[2] = {lifted.stock_dll, dll};
        const char* names[2] = {"stock", "ours"};
        bool ran = true;
        for (int s = 0; s < 2; ++s) {
            const fs::path log = work / ("drive_" + label + "_" + names[s] + ".txt");
            const auto code = run_self({L"--drive", modules[s].wstring(), scn.wstring(), L"--catalog", catalog.wstring(), L"--vars", vars.wstring(), L"--per-class-offsets", L"--net-vars"},
                                       log, timeout_ms);
            side[s] = read_drive_log(log);
            if (!code || side[s].verdict.empty()) {
                std::printf("CHAIN FAIL %s: the %s drive %s (see %s)\n", label.c_str(), names[s],
                            code ? ("exited " + std::to_string(*code) + " with no verdict").c_str() : "did not finish", log.string().c_str());
                ran = false;
            }
        }
        if (!ran) {
            ++differing;
            continue;
        }
        if (!side[0].verdict.starts_with("DRIVE PASS")) {
            std::printf("CHAIN FAIL %s: stock does not meet the scenario: %s\n", label.c_str(), side[0].verdict.c_str());
            ++differing;
            continue;
        }
        const std::vector<std::string>& a = side[0].behaviour;
        const std::vector<std::string>& b = side[1].behaviour;
        std::size_t k = 0;
        while (k < a.size() && k < b.size() && a[k] == b[k]) ++k;
        if (k == a.size() && k == b.size()) {
            std::printf("CHAIN SAME %s: %zu lines identical (%zu node entries, %zu variable snapshots); ours: %s\n", label.c_str(),
                        a.size(), side[0].traces, side[0].snapshots, side[1].verdict.c_str());
            continue;
        }
        ++differing;
        std::printf("CHAIN DIFFERS %s at line %zu:\n  stock: %s\n  ours:  %s\n", label.c_str(), k + 1,
                    k < a.size() ? a[k].substr(0, 400).c_str() : "(ended)", k < b.size() ? b[k].substr(0, 400).c_str() : "(ended)");
    }
    if (differing != 0) {
        std::printf("CHAIN FAIL %s: %d of %zu scenarios differ from stock or did not run\n", name.c_str(), differing, scenarios.size());
        return 1;
    }
    std::printf("CHAIN PASS %s: cache hit, host check, %zu scenarios identical to stock\n", name.c_str(), scenarios.size());
    return 0;
}
