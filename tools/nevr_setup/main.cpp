// nevr_setup: the editor's nevr install, update, repair and rollback from a console (NEVR_DESIGN 6.2).
//   nevr_setup status   --game <dir> [--json]
//   nevr_setup plan     --game <dir> [--version V]
//   nevr_setup install  --game <dir> --yes [--version V] [--move-maps|--copy-maps|--leave-maps] [--clean-old-root] [--override-hold]
//   nevr_setup rollback --journal <file> (--dry-run | --yes)
// Exit codes: 0 done, 1 failed, 2 plan printed without --yes, 3 refused (offline, unverified, held, bad arguments).
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include <echo/distribution/nevr_layout.hpp>
#include <echo/nevr/nevr_flow.hpp>
#include <echo/nevr/nevr_local.hpp>
#include <echo/nevr/nevr_trust.hpp>

namespace fs = std::filesystem;
using namespace echo::nevr;

namespace {

std::string utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int   size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size, nullptr, nullptr);
    return out;
}
std::string utf8(const fs::path& path) { return utf8(path.wstring()); }

std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", static_cast<unsigned>(c));
            out += escaped;
            continue;
        }
        out += c;
    }
    return out + "\"";
}

void print_status(const echo::Status& status) {
    for (const echo::Diagnostic& d : status.diagnostics()) std::cout << "  " << d.code << ": " << d.message << "\n";
}

struct Options {
    std::wstring             command;
    fs::path                 game, journal, nevr_root;
    std::string              version;
    bool                     json = false, yes = false, dry_run = false, override_hold = false;
    MapMigrationChoice       maps;
    std::vector<std::string> errors;
};

Options parse(int argc, wchar_t** argv) {
    Options options;
    if (argc < 2) {
        options.errors.push_back("no command; use status, plan, install or rollback");
        return options;
    }
    options.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::wstring flag = argv[i];
        const auto value = [&]() -> std::wstring {
            if (i + 1 < argc) return argv[++i];
            options.errors.push_back(utf8(flag) + " needs a value");
            return {};
        };
        if (flag == L"--game") options.game = value();
        else if (flag == L"--journal") options.journal = value();
        else if (flag == L"--version") options.version = utf8(value());
        else if (flag == L"--nevr-root-for-tests") options.nevr_root = value();
        else if (flag == L"--json") options.json = true;
        else if (flag == L"--yes") options.yes = true;
        else if (flag == L"--dry-run") options.dry_run = true;
        else if (flag == L"--override-hold") options.override_hold = true;
        else if (flag == L"--move-maps") options.maps.mode = MapMigrationChoice::Mode::Move;
        else if (flag == L"--copy-maps") options.maps.mode = MapMigrationChoice::Mode::Copy;
        else if (flag == L"--leave-maps") options.maps.mode = MapMigrationChoice::Mode::Leave;
        else if (flag == L"--clean-old-root") options.maps.clean_old_root = true;
        else options.errors.push_back("unknown flag " + utf8(flag));
    }
    return options;
}

// The hidden test root is honoured only inside %TEMP%, so it can never aim the tool at a real profile.
bool under_temp(const fs::path& dir) {
    wchar_t temp[MAX_PATH + 1] = {};
    if (GetTempPathW(MAX_PATH + 1, temp) == 0) return false;
    std::error_code    ec;
    const std::wstring root = fs::weakly_canonical(fs::path(temp), ec).wstring();
    const std::wstring path = fs::weakly_canonical(fs::absolute(dir, ec), ec).wstring();
    return !ec && !root.empty() && path.size() > root.size() && _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0;
}

fs::path exe_dir() {
    wchar_t buffer[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return fs::path(buffer).parent_path();
}

// The release package carries the plugin in <app>\loader\; a build folder has it beside the exe.
fs::path bundled_plugin() {
    const fs::path packaged = exe_dir() / "loader" / "EchoMapLoader.dll";
    std::error_code ec;
    return fs::is_regular_file(packaged, ec) ? packaged : exe_dir() / "EchoMapLoader.dll";
}

std::string_view status_name(NevrStatus status) {
    switch (status) {
    case NevrStatus::Installed: return "installed";
    case NevrStatus::Broken: return "broken";
    case NevrStatus::Absent: return "absent";
    }
    return "absent";
}

std::string_view block_name(ConfigBlockState state) {
    switch (state) {
    case ConfigBlockState::Absent: return "absent";
    case ConfigBlockState::Current: return "current";
    case ConfigBlockState::Stale: return "stale";
    case ConfigBlockState::ForeignEntry: return "foreign_entry";
    case ConfigBlockState::Unmergeable: return "unmergeable";
    case ConfigBlockState::NoFile: return "no_file";
    }
    return "absent";
}

int run_status(const NevrInstallState& state, const NextStep& step, const LatestCheck& latest, bool json) {
    if (json) {
        std::cout << "{\"status\":" << json_string(status_name(state.status)) << ",\"host_version\":" << json_string(state.host.product_version)
                  << ",\"runtime_version\":" << json_string(state.runtime.product_version)
                  << ",\"record_release\":" << json_string(state.record.release) << ",\"plugin_present\":" << (state.plugin.present ? "true" : "false")
                  << ",\"plugin_current\":" << (state.plugin_current ? "true" : "false")
                  << ",\"config_block\":" << json_string(block_name(state.config.plugin_block))
                  << ",\"update_paused\":" << (state.config.pause_block ? "true" : "false") << ",\"hold\":" << (state.hold.active ? "true" : "false")
                  << ",\"stable\":" << json_string(latest.stable) << ",\"line\":" << json_string(step.status) << ",\"notes\":[";
        for (std::size_t i = 0; i < latest.notes.size(); ++i) std::cout << (i ? "," : "") << json_string(latest.notes[i]);
        std::cout << "]}\n";
        return 0;
    }
    std::cout << step.status << "\n";
    std::cout << "  nevr: " << status_name(state.status) << (state.runtime.product_version.empty() ? "" : ", runtime " + state.runtime.product_version)
              << (state.record.release.empty() || state.record.release == state.runtime.product_version ? ""
                                                                                                         : ", host installed as " + state.record.release)
              << "\n  map loader plugin: " << (state.plugin.present ? (state.plugin_current ? "current" : "differs from this editor's") : "missing")
              << "\n  config.yaml entry: " << block_name(state.config.plugin_block) << "\n";
    for (const std::string& note : latest.notes) std::cout << "  " << note << "\n";
    return 0;
}

int run_rollback(const Options& options) {
    if (options.journal.empty() || options.dry_run == options.yes) {
        std::cerr << "rollback needs --journal <file> and exactly one of --dry-run or --yes\n";
        return 3;
    }
    std::vector<std::string> lines;
    const RollbackResult     result = rollback(options.journal, options.dry_run, LocalSeams{}, &lines);
    for (const std::string& line : lines) std::cout << line << "\n";
    switch (result) {
    case RollbackResult::NotNeeded: std::cout << "Nothing to roll back.\n"; return 0;
    case RollbackResult::Done: std::cout << (options.dry_run ? "Dry run: the rows above would be restored.\n" : "Rolled back.\n"); return 0;
    case RollbackResult::NotDone: std::cout << "Not rolled back.\n"; return 1;
    }
    return 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    Options options = parse(argc, argv);
    const bool known = options.command == L"status" || options.command == L"plan" || options.command == L"install" || options.command == L"rollback";
    if (!known && options.errors.empty()) options.errors.push_back("unknown command " + utf8(options.command));
    if (options.command != L"rollback" && options.game.empty()) options.errors.push_back("--game <Echo VR folder> is required");
    if (!options.nevr_root.empty() && !under_temp(options.nevr_root)) options.errors.push_back("--nevr-root-for-tests must be inside %TEMP%");
    if (!options.errors.empty()) {
        for (const std::string& e : options.errors) std::cerr << "nevr_setup: " << e << "\n";
        return 3;
    }
    if (options.command == L"rollback") return run_rollback(options);

    const fs::path nevr_root = options.nevr_root.empty() ? default_nevr_root() : options.nevr_root;
    if (nevr_root.empty()) {
        std::cerr << "nevr_setup: LOCALAPPDATA is not set, so there is no nevr folder\n";
        return 3;
    }
    const fs::path   bin = game_bin_dir(options.game);
    const fs::path   lroot = loader_root(nevr_root);
    NevrInstallState state = detect_nevr(bin, nevr_root, bundled_plugin());
    TrustSeams       seams;
    // In a test root the release check stays offline: nothing here reaches the network.
    if (!options.nevr_root.empty()) {
        seams.fetch = [](std::string_view, std::uint64_t, bool, std::string_view) -> echo::Result<HttpResponse> {
            return std::vector{echo::Diagnostic{echo::Severity::Blocking, "NEVR.TEST_OFFLINE", "a test root never reaches the network", {}, {}}};
        };
    }
    const LatestCheck latest = check_latest(seams, lroot / std::wstring(echo::nevr_layout::kStateDir), std::chrono::system_clock::now(),
                                            options.command != L"status");
    std::optional<CompatVerdict> compat;
    if (latest.state == LatestCheck::State::Verified) compat = check_compat(seams, "v" + (options.version.empty() ? latest.stable : options.version));
    NextStep step = next_step(state, latest, compat ? &*compat : nullptr);
    if (options.command == L"status") return run_status(state, step, latest, options.json);

    std::cout << step.status << "\n";
    for (const std::string& note : latest.notes) std::cout << "  " << note << "\n";
    if (!step.action) {
        std::cout << "Nothing to install.\n";
        return step.kind == NextStep::Kind::UpToDate || step.kind == NextStep::Kind::AheadOfStable ? 0 : 3;
    }
    if (compat && compat->verdict == Compat::TooOld) {
        std::cout << "Refused: " << compat->why << "\n";
        return 3;
    }
    if (step.kind == NextStep::Kind::Held && !options.override_hold) {
        std::cout << "Held: " << (compat ? compat->why : std::string()) << "\nRun again with --override-hold to install anyway.\n";
        return 3;
    }
    const std::string version = options.version.empty() ? step.version : options.version;
    FetchProgress     progress;
    echo::Result<VerifiedPackage> package =
        fetch_and_verify_package(*latest.manifest, version, "windows-zip", lroot / std::wstring(echo::nevr_layout::kPackagesDir), seams, progress);
    if (!package.has_value()) {
        std::cout << "The nevr v" << version << " package could not be fetched and verified; nothing was changed.\n";
        for (const echo::Diagnostic& d : package.diagnostics()) std::cout << "  " << d.code << ": " << d.message << "\n";
        return 3;
    }
    const InstallPlan plan = plan_install(*step.action, package.value(), state, options.maps, bin, nevr_root, LocalSeams{});
    std::cout << action_name(*step.action) << " nevr v" << version << (plan.needs_elevation ? " (needs administrator rights)" : "") << ":\n";
    for (const PlanItem& item : plan.items) {
        std::cout << "  [" << plan_kind_name(item.kind) << "] " << item.text;
        if (!item.from.empty() || !item.to.empty()) std::cout << "  (" << utf8(item.from) << " -> " << utf8(item.to) << ")";
        std::cout << (item.elevated ? " [elevated]" : "") << "\n";
    }
    if (!plan.nevr_plan_json.empty()) std::cout << "  nevr's own plan: " << plan.nevr_plan_json << "\n";
    if (!plan.refusal.ok()) {
        std::cout << "Refused; nothing was changed:\n";
        print_status(plan.refusal);
        return 3;
    }
    if (options.command == L"plan") return 0;
    if (!options.yes) {
        std::cout << "Nothing was changed. Run again with --yes to make these changes.\n";
        return 2;
    }
    const InstallOutcome outcome = run_install(*step.action, package.value(), options.maps, bin, nevr_root, bundled_plugin(), LocalSeams{});
    if (!outcome.journal.empty()) std::cout << "Journal: " << utf8(outcome.journal) << "\n";
    if (outcome.status.ok()) {
        std::cout << "Done: " << next_step(outcome.after, latest, nullptr).status << "\n";
        return 0;
    }
    std::cout << "Failed:\n";
    print_status(outcome.status);
    if (outcome.rollback == RollbackResult::Done) std::cout << "Rolled back: the game is as it was before.\n";
    if (outcome.rollback == RollbackResult::NotDone) {
        std::cout << "Not rolled back. Do these by hand:\n";
        for (const std::string& line : outcome.manual_steps) std::cout << "  " << line << "\n";
    }
    return 1;
}
