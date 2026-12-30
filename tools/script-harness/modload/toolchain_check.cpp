// S1: the script toolchain, checked the way a user's machine would meet it.
//
// Every refusal here has a control that must go red: a missing vswhere, a missing 14.38, an extra
// export, an import, a truncated image, a compile error. A green run without those would only show
// that the happy path is happy.

#include "harness.hpp"

#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/ledger.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

int failures = 0;

void report(const char* label, bool ok, const std::string& detail) {
    std::printf("%-52s %-9s %s\n", label, ok ? "PASS" : "**FAIL**", detail.c_str());
    if (!ok) ++failures;
}

bool has_code(std::span<const echo::Diagnostic> diags, std::string_view code) {
    return std::any_of(diags.begin(), diags.end(),
                       [&](const echo::Diagnostic& d) { return d.code == code; });
}

bool mentions(std::span<const echo::Diagnostic> diags, std::string_view text) {
    return std::any_of(diags.begin(), diags.end(), [&](const echo::Diagnostic& d) {
        return d.message.find(text) != std::string::npos;
    });
}

std::string first_message(std::span<const echo::Diagnostic> diags) {
    if (diags.empty()) return "(no diagnostic)";
    std::string m = diags.front().message;
    std::replace(m.begin(), m.end(), '\n', ' ');
    return m.size() > 150 ? m.substr(0, 150) + "..." : m;
}

echo::keys::MapScopedKey key(const char* name) {
    return echo::keys::map_scoped("s1_toolchain", name).value();
}

// Uses what /NODEFAULTLIB takes away: a large zero-init and a large struct copy make the compiler
// call memset and memcpy, and the float makes it reference _fltused.
constexpr const char* kSmokeSource = R"(
struct Big { unsigned char bytes[4096]; };
static Big g_copy;
extern "C" __declspec(noinline) void fill(Big* b, unsigned char v) {
    for (int i = 0; i < 4096; ++i) b->bytes[i] = static_cast<unsigned char>(v + i);
}
extern "C" __declspec(dllexport) void setup_bindings(void** slots) {
    Big zeroed = {};
    fill(&zeroed, static_cast<unsigned char>(reinterpret_cast<unsigned long long>(slots[0])));
    g_copy = zeroed;
    Big cleared = {};
    float scale = static_cast<float>(g_copy.bytes[4095]) * 0.5f;
    slots[1] = reinterpret_cast<void*>(static_cast<unsigned long long>(scale));
    slots[2] = reinterpret_cast<void*>(static_cast<unsigned long long>(cleared.bytes[100] + g_copy.bytes[7]));
}
)";

}  // namespace

int run_toolchain_check(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --toolchain <StreamingScriptWin10-dir> <work-dir>\n");
        return 2;
    }
    const fs::path corpus = argv[2];
    const fs::path work = argv[3];
    fs::create_directories(work);

    std::printf("\n  discovery\n");
    const echo::Result<es::MsvcToolset> toolset = es::find_script_toolset();
    report("pinned toolset found through vswhere", toolset.ok(),
           toolset.ok() ? "MSVC " + toolset.value().version + " at " + toolset.value().bin.string()
                        : first_message(toolset.diagnostics()));
    if (!toolset.ok()) {
        std::printf("\n%s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    report("  it is 14.38, not the newest installed", toolset.value().version.rfind("14.38.", 0) == 0,
           toolset.value().version);

    std::printf("\n  no-toolchain controls (must BLOCK with the install step)\n");
    es::ToolsetQuery no_vs;
    no_vs.vswhere = work / "no-such-dir" / "vswhere.exe";
    const auto missing_vs = es::find_script_toolset(no_vs);
    report("no Visual Studio at all: blocks",
           !missing_vs.ok() && has_code(missing_vs.diagnostics(), "SCR.TOOLCHAIN.MISSING"),
           first_message(missing_vs.diagnostics()));
    report("  and names the install command",
           mentions(missing_vs.diagnostics(), "winget install --id Microsoft.VisualStudio.2022.BuildTools") &&
               mentions(missing_vs.diagnostics(), es::kScriptToolsetComponent),
           "");

    es::ToolsetQuery wrong_version;
    wrong_version.version = "14.99";
    const auto missing_version = es::find_script_toolset(wrong_version);
    report("Visual Studio without the pinned version: blocks",
           !missing_version.ok() && has_code(missing_version.diagnostics(), "SCR.TOOLCHAIN.MISSING") &&
               mentions(missing_version.diagnostics(), "Found:"),
           first_message(missing_version.diagnostics()));

    // The product path: a scripted graph through emit_script_dll with no toolchain.
    const es::CodegenBackend no_toolchain_backend{no_vs};
    es::ScriptGraph graph;
    graph.asset = "s1_no_toolchain_control";
    const echo::Result<es::Dll> blocked =
        es::emit_script_dll(no_toolchain_backend, es::CoverageLedger{}, graph, "control_actor");
    report("emit_script_dll with no toolchain: BLOCKS, no module",
           !blocked.ok() && !blocked.has_value() &&
               has_code(blocked.diagnostics(), "SCR.BUILD.BACKEND_UNAVAILABLE") &&
               mentions(blocked.diagnostics(), "winget install"),
           first_message(blocked.diagnostics()));
    std::string why_not;
    es::CodegenBackend{}.available(why_not);
    report("with the toolchain present, available() does not ask for it",
           why_not.find("winget install") == std::string::npos, "");

    std::printf("\n  pe_validate on the stock corpus (every shipped module must pass)\n");
    std::size_t stock = 0, stock_ok = 0;
    std::string first_bad;
    for (const auto& e : fs::directory_iterator(corpus)) {
        if (!e.is_regular_file()) continue;
        auto m = es::ScriptModule::open(read_bytes(e.path()), e.path().stem().string());
        if (!m.ok()) continue;
        ++stock;
        const echo::Status v = es::pe_validate(m.value().dll(), m.value().asset());
        if (v.ok()) ++stock_ok;
        else if (first_bad.empty()) first_bad = m.value().asset() + ": " + first_message(v.diagnostics());
    }
    report("stock modules satisfy pe_validate", stock > 0 && stock_ok == stock,
           std::to_string(stock_ok) + " of " + std::to_string(stock) + " " + first_bad);

    std::printf("\n  freestanding build\n");
    const auto smoke = es::build_script_dll(toolset.value(), kSmokeSource, key("smoke"), work);
    report("builds with no CRT, no SDK, no INCLUDE/LIB", smoke.ok(),
           smoke.ok() ? smoke.value().dll.filename().string() : first_message(smoke.diagnostics()));
    report("  named %016llx.dll from map_scoped",
           smoke.ok() && smoke.value().dll.filename() ==
                             es::script_dll_file_name(key("smoke").hash),
           es::script_dll_file_name(key("smoke").hash));
    if (smoke.ok()) {
        const HMODULE h = LoadLibraryW(smoke.value().dll.wstring().c_str());
        using SetupFn = void (*)(void**);
        const auto setup = h ? reinterpret_cast<SetupFn>(GetProcAddress(h, "setup_bindings")) : nullptr;
        void* slots[3] = {reinterpret_cast<void*>(3ull), nullptr, nullptr};
        if (setup) setup(slots);
        // fill(v=3): bytes[i] = (3 + i) & 0xFF, so bytes[4095] = 2 and bytes[7] = 10.
        report("  loads and runs our memset/memcpy correctly",
               setup && slots[1] == reinterpret_cast<void*>(1ull) &&
                   slots[2] == reinterpret_cast<void*>(10ull),
               "slots[1]=" + std::to_string(reinterpret_cast<unsigned long long>(slots[1])) +
                   " slots[2]=" + std::to_string(reinterpret_cast<unsigned long long>(slots[2])));
        if (h) FreeLibrary(h);
    }

    std::printf("\n  must-fail controls (each must refuse)\n");
    const std::string extra_export = std::string(kSmokeSource) +
                                     "extern \"C\" __declspec(dllexport) long long next_node() { return 1; }\n";
    const auto two_exports = es::build_script_dll(toolset.value(), extra_export, key("two_exports"), work);
    report("a second export (the old next_node bug)",
           !two_exports.ok() && has_code(two_exports.diagnostics(), "SCR.BUILD.PE_INVALID") &&
               mentions(two_exports.diagnostics(), "next_node"),
           first_message(two_exports.diagnostics()));

    const std::string importing = std::string(kSmokeSource) +
                                  "extern \"C\" __declspec(dllimport) void __stdcall Sleep(unsigned long);\n"
                                  "extern \"C\" void nap() { Sleep(1); }\n"
                                  "extern \"C\" __declspec(dllexport) void* keep_nap() { return (void*)&nap; }\n";
    const auto imports = es::build_script_dll(toolset.value(), importing, key("imports"), work);
    report("a Windows API call cannot link freestanding",
           !imports.ok() && has_code(imports.diagnostics(), "SCR.BUILD.LINK_FAILED") &&
               mentions(imports.diagnostics(), "Sleep"),
           first_message(imports.diagnostics()));

    const auto broken = es::build_script_dll(toolset.value(), "this is not C++;", key("broken"), work);
    report("a compile error blocks and carries cl's output",
           !broken.ok() && has_code(broken.diagnostics(), "SCR.BUILD.COMPILE_FAILED") &&
               mentions(broken.diagnostics(),
                        es::script_dll_file_name(key("broken").hash).substr(0, 16) + ".cpp(1): error C"),
           first_message(broken.diagnostics()));

    wchar_t system_dir[MAX_PATH];
    GetSystemDirectoryW(system_dir, MAX_PATH);
    const std::vector<echo::u8> windows_dll = read_bytes(fs::path(system_dir) / "version.dll");
    const echo::Status v_win = es::pe_validate(windows_dll, "version.dll");
    report("a real Windows DLL (imports + exports)",
           !windows_dll.empty() && !v_win.ok() && mentions(v_win.diagnostics(), "imports"),
           first_message(v_win.diagnostics()));

    const std::vector<echo::u8> exe = read_bytes(toolset.value().cl());
    const echo::Status v_exe = es::pe_validate(exe, "cl.exe");
    report("an EXE", !v_exe.ok() && mentions(v_exe.diagnostics(), "not a DLL"),
           first_message(v_exe.diagnostics()));

    if (smoke.ok()) {
        const std::vector<echo::u8> good = read_bytes(smoke.value().dll);
        const std::vector<echo::u8> truncated(good.begin(), good.begin() + std::min<std::size_t>(good.size(), 300));
        const echo::Status v_trunc = es::pe_validate(truncated, "truncated");
        report("a truncated image", !v_trunc.ok(), first_message(v_trunc.diagnostics()));

        std::vector<echo::u8> renamed = good;
        const std::string wanted = "setup_bindings";
        const auto at = std::search(renamed.begin(), renamed.end(), wanted.begin(), wanted.end());
        if (at != renamed.end()) at[0] = 'S';
        const echo::Status v_renamed = es::pe_validate(renamed, "renamed");
        report("the export renamed by one byte", at != renamed.end() && !v_renamed.ok(),
               first_message(v_renamed.diagnostics()));
    }

    std::printf("\n%s: %d failure(s)\n", failures == 0 ? "TOOLCHAIN PASS" : "TOOLCHAIN FAIL", failures);
    return failures == 0 ? 0 : 1;
}
