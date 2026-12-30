// --portable-selftest: checks an unzipped release folder on the machine it runs on, one line per check.
// Everything it reads is found beside the exe through MANIFEST.txt, never through a source tree or PATH.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <imgui.h>
#include <ui/map_templates.hpp>
#include <ui/script_export.hpp>

#include "theme.hpp"

#include <algorithm>
#include <iterator>

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

struct ManifestEntry {
    std::string     path;   // as written, backslashes, relative to the exe folder
    std::uintmax_t  bytes = 0;
};

struct Manifest {
    bool                       read = false;
    std::string                dbgcore;   // the text after "dbgcore: "
    std::vector<ManifestEntry> files;
};

fs::path utf8_path(const std::string& text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), n);
    return fs::path(wide);
}

Manifest read_manifest(const fs::path& file) {
    Manifest      manifest;
    std::ifstream in(file, std::ios::binary);
    if (!in) return manifest;
    manifest.read = true;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("dbgcore: ", 0) == 0) {
            manifest.dbgcore = line.substr(9);
            continue;
        }
        const std::size_t first = line.find('\t');
        const std::size_t second = first == std::string::npos ? first : line.find('\t', first + 1);
        if (second == std::string::npos || line[0] == '#') continue;
        ManifestEntry entry;
        entry.path = line.substr(second + 1);
        try {
            entry.bytes = std::stoull(line.substr(first + 1, second - first - 1));
        } catch (const std::exception&) {
            continue;
        }
        manifest.files.push_back(std::move(entry));
    }
    return manifest;
}

bool listed(const Manifest& manifest, const std::string& path) {
    for (const ManifestEntry& e : manifest.files) {
        if (_stricmp(e.path.c_str(), path.c_str()) == 0) return true;
    }
    return false;
}

std::string joined(const std::vector<std::string>& names) {
    constexpr std::size_t shown = 10;
    std::string           text;
    for (std::size_t i = 0; i < names.size() && i < shown; ++i) text += (i ? ", " : "") + names[i];
    if (names.size() > shown) text += " and " + std::to_string(names.size() - shown) + " more";
    return text;
}

std::string narrow_text(const wchar_t* text) {
    const int   n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// The size must match too: a truncated copy opens but is not the shipped file.
std::string check_files(const fs::path& root, const Manifest& manifest) {
    std::vector<std::string> bad;
    for (const ManifestEntry& e : manifest.files) {
        std::ifstream in(root / utf8_path(e.path), std::ios::binary | std::ios::ate);
        if (!in) bad.push_back(e.path + " (cannot open)");
        else if (static_cast<std::uintmax_t>(in.tellg()) != e.bytes) bad.push_back(e.path + " (size differs)");
    }
    return bad.empty() ? std::string() : joined(bad);
}

// The fonts load the way the editor loads them: apply_theme on a scratch ImGui context, then an atlas build.
std::string check_fonts(const fs::path& ui_dir) {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGuiContext* scratch = ImGui::CreateContext();
    ImGui::SetCurrentContext(scratch);
    std::string error;
    if (apply_theme(interface_prefs().theme, ui_dir, 1.f, error)) {
        const Fonts& f = fonts();
        if (!f.ui || !f.title || !f.status || !f.mono || !f.gizmo) error = "a font in ui\\ did not load";
        else if (!ImGui::GetIO().Fonts->Build()) error = "the font atlas did not build from ui\\";
    }
    ImGui::DestroyContext(scratch);
    ImGui::SetCurrentContext(previous);
    return error;
}

// The tooltip and menu text: the table must read and hold a key every build uses.
std::string check_ui_text(const fs::path& file) {
    std::string error;
    if (!load_ui_text(file, error)) return error;
    constexpr const char* kProbe = "url.nevr_releases";
    return std::string_view(ui_text(kProbe)) == kProbe ? echo::path_utf8(file.filename()) + " has no " + kProbe + " row" : std::string();
}

// Kits and templates are generated on this PC (ui/generated_content): their generators and recipes must ship.
std::string check_generators(const fs::path& root, std::size_t& recipes) {
    std::vector<std::string> missing;
    for (const wchar_t* exe : {L"make_kits.exe", L"make_templates.exe"})
        if (!fs::is_regular_file(root / exe)) missing.push_back(echo::path_utf8(fs::path(exe)));
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root / L"data" / L"kits" / L"recipes", ec))
        if (e.path().extension() == ".tsv") ++recipes;
    if (recipes == 0) missing.push_back("data\\kits\\recipes\\*.tsv");
    return missing.empty() ? std::string() : "missing " + joined(missing);
}

std::string dxr_tier_text(D3D12_RAYTRACING_TIER tier) {
    if (tier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED) return "not supported (Bake needs DXR)";
    const int value = static_cast<int>(tier);   // 10 is tier 1.0, 11 is 1.1, 12 is 1.2
    return "tier " + std::to_string(value / 10) + "." + std::to_string(value % 10);
}

bool check_device(std::string& detail) {
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        detail = "DXGI 1.6 factory cannot be created";
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        ComPtr<ID3D12Device> device;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) continue;
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
        const bool known = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5));
        detail = narrow_text(desc.Description) + ", DXR "
                 + (known ? dxr_tier_text(options5.RaytracingTier) : std::string("unknown (OPTIONS5 query failed)"));
        return true;
    }
    detail = "no hardware adapter creates a feature level 12.0 device";
    return false;
}

std::string check_script_check(const fs::path& root) {
    const fs::path exe = root / L"script_check.exe";
    if (!fs::exists(exe)) return "script_check.exe is missing";
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE              read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) return "no pipe for its output";
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{sizeof startup};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    std::wstring        line = L"\"" + exe.wstring() + L"\" --version";
    const BOOL started = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        root.c_str(), &startup, &process);
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        return "cannot start (error " + std::to_string(GetLastError()) + ")";
    }
    std::string output;
    char        buffer[256];
    DWORD       got = 0;
    while (output.size() < 4096 && ReadFile(read_end, buffer, sizeof buffer, &got, nullptr) && got > 0) output.append(buffer, got);
    CloseHandle(read_end);
    const bool  finished = WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0;
    DWORD       code = 1;
    if (finished) GetExitCodeProcess(process.hProcess, &code);
    else TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
    if (!finished) return "did not finish in 30 s";
    if (code != 0 || output.rfind("script_check ", 0) != 0) {
        return "exit " + std::to_string(code) + ", printed \"" + output.substr(0, 200) + "\"";
    }
    return {};
}

// The runtime stock lift: the cache refuses an entry written under another lifter version (no game
// needed), and with a game install the first scripts lift whole or name why not.
std::string check_stock_lift(const fs::path& corpus, std::string& passed) {
    const script::LiftVersion version = script::stock_lift_version();
    const fs::path cache = fs::temp_directory_path() / ("echo_selftest_lift_" + std::to_string(GetCurrentProcessId()));
    const script::StockLift entry{0x1234, {}, "no recognizer yet for its event listeners (event_handler)"};
    const fs::path file = script::stock_lift_cache_file(cache, std::string(64, '0'), entry.asset);
    const bool written = script::write_stock_lift_cache(file, version, entry);
    const bool same = written && script::read_stock_lift_cache(file, version).has_value();
    const bool stale_refused = written && !script::read_stock_lift_cache(file, script::LiftVersion{version.a + 1, version.b}).has_value();
    std::error_code ec;
    fs::remove_all(cache, ec);
    if (!same) return "the lift cache does not read back an entry written under its own version";
    if (!stale_refused) return "the lift cache accepted an entry written under another lifter version";

    const fs::path scripts = corpus / L"StreamingScriptWin10";
    if (corpus.empty() || !fs::is_directory(scripts)) {
        passed = "cache refuses stale entries; no game install is configured, so no script was lifted";
        return {};
    }
    std::string catalog_error;
    const script::NodeCatalog* catalog = ui::script_catalog(&catalog_error);
    if (catalog == nullptr) return catalog_error;
    std::vector<fs::path> files;
    for (const auto& f : fs::directory_iterator(scripts, ec)) {
        if (f.path().extension() == L".bin") files.push_back(f.path());
    }
    std::sort(files.begin(), files.end());
    files.resize((std::min<std::size_t>)(files.size(), 5));
    if (files.empty()) return "the game install's StreamingScriptWin10 holds no script";
    std::size_t whole = 0;
    double millis = 0;
    for (const fs::path& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        const std::wstring stem = f.stem().wstring();
        const u64 asset = stem.rfind(L"0x", 0) == 0 ? std::wcstoull(stem.c_str() + 2, nullptr, 16) : 0;   // a named container: 0 only names the graph
        const script::StockLift lift = script::lift_stock_script(std::move(bytes), asset, *catalog);
        if (!lift.complete() && lift.reason.empty()) return echo::path_utf8(f.filename()) + " neither lifted whole nor named why";
        whole += lift.complete();
        millis += lift.millis;
    }
    passed = "cache refuses stale entries; " + std::to_string(files.size()) + " stock scripts lifted from the game install (" +
             std::to_string(whole) + " whole, the rest with a reason), " + std::to_string(static_cast<int>(millis / files.size())) +
             " ms each";
    return {};
}

}  // namespace

int run_portable_selftest(const std::filesystem::path& root, const std::filesystem::path& corpus, std::ostream& out) {
    int        failures = 0;
    const auto report = [&](const char* name, const std::string& problem, const std::string& passed) {
        if (!problem.empty()) ++failures;
        out << (problem.empty() ? "PASS  " : "FAIL  ") << name << ": " << (problem.empty() ? passed : problem) << "\n";
    };

    const Manifest manifest = read_manifest(root / L"MANIFEST.txt");
    report("manifest", manifest.read && !manifest.files.empty() ? std::string() : "MANIFEST.txt beside the exe is missing or lists no file",
           std::to_string(manifest.files.size()) + " files listed");

    report("bundled files", manifest.read ? check_files(root, manifest) : "not checked (no manifest)",
           "every listed file opens at its listed size");

    report("ui fonts", check_fonts(root / L"ui"), "Inter, JetBrains Mono and the Lucide icons load from ui\\");
    report("ui text", check_ui_text(root / L"ui" / L"ui_text.tsv"), "ui\\ui_text.tsv reads");

    std::string catalog_error;
    report("script catalogue", ui::script_catalog(&catalog_error) ? std::string() : catalog_error, "script\\ loads");

    std::size_t       recipes = 0;
    const std::string generator_problem = check_generators(root, recipes);
    report("kit and template generators", generator_problem, "make_kits.exe, make_templates.exe and " + std::to_string(recipes) + " kit recipes");

    std::string device;
    const bool  device_ok = check_device(device);
    report("d3d12 device", device_ok ? std::string() : device, device);

    const std::string script_check = check_script_check(root);
    report("script_check --version", script_check, "runs");

    std::string       lift_passed;
    const std::string lift_problem = check_stock_lift(corpus, lift_passed);
    report("stock script lift", lift_problem, lift_passed);

    const bool loader = fs::is_regular_file(root / L"loader" / L"EchoMapLoader.dll");
    report("EchoMapLoader.dll", loader ? std::string() : "loader\\EchoMapLoader.dll is missing", "present in loader\\");

    const bool        bundled = manifest.dbgcore == "bundled";
    const bool        present = fs::exists(root / L"loader" / L"dbgcore.dll");
    const bool        beside_exe = fs::exists(root / L"dbgcore.dll");
    std::string       dbgcore_problem;
    if (manifest.dbgcore.empty()) dbgcore_problem = "the manifest has no dbgcore: line";
    else if (beside_exe) dbgcore_problem = "dbgcore.dll sits beside the exe; it belongs in the game folder only";
    else if (present != bundled) {
        dbgcore_problem = std::string("loader\\dbgcore.dll present=") + (present ? "yes" : "no") + " but the manifest says \"" + manifest.dbgcore + "\"";
    } else if (bundled && !listed(manifest, "loader\\dbgcore.dll")) {
        dbgcore_problem = "loader\\dbgcore.dll is not in the manifest's file list";
    }
    report("dbgcore.dll", dbgcore_problem, (present ? "present, manifest: " : "absent, manifest: ") + manifest.dbgcore);

    out << (failures == 0 ? "PORTABLE SELFTEST PASS" : "PORTABLE SELFTEST FAIL (" + std::to_string(failures) + " checks)") << "\n";
    out.flush();
    return failures == 0 ? 0 : 1;
}

}  // namespace echo::shell
