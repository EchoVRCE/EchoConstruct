#include "batch.hpp"

#include <cstdio>
#include <filesystem>
#include <string>

#include <windows.h>

namespace {

namespace fs = std::filesystem;

void print_diagnostics(std::span<const echo::Diagnostic> diagnostics) {
    for (const echo::Diagnostic& d : diagnostics) {
        std::printf("REFUSED %s: %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
    }
}

int usage() {
    std::printf(
        "echo_play --batch <batch.tsv> --install <staging install> --out <dir>\n"
        "          [--dry-run] [--exe <dummy echovr.exe>] [--no-loader] [--min-free-gb <n>]\n"
        "          [--allow-real-install <pre-staging sha256 manifest>]   owner opt-in for an install under Program Files\n"
        "          [--maps-dir <dir>]   rung maps by file name from <dir>    [--poses <dir>]   rig pose sources (dry run)\n"
        "          [--block-network]   kill the game and stop the batch on any connection outside this PC (off by default)\n"
        "echo_play --check-real-install <install> <pre-staging sha256 manifest>   the opt-in check alone (stage.ps1)\n"
        "echo_play --validate <batch.tsv>\n"
        "echo_play selftest <scratch dir>\n"
        "echo_play export <corpus root> <stock level> <out.kfclvl> <game folder>   a playable map named after <out>'s stem\n"
        "echo_play export-bench <corpus root> <level> <out.kfclvl>   times the writer on the raw stock rows (not a playable map)\n"
        "echo_play export-as <corpus root> <stock level> <map name> <parent level> <game folder> <out dir> [--submode payload|capture_point]\n"
        "echo_play export-edited <corpus root> template:|blank:|red-fog-template:<key>|respawn:|copy:|red-fog:<stock level> <map name> <game folder> <out dir>\n"
        "          a game folder of --stand-in-install classifies against <out dir>\\stand_in, made from the corpus\n"
        "echo_play export-host-copy <corpus root> <host level> <stock sub-level> <copy suffix> <game folder> <out dir> [--install]\n"
        "          writes <out dir> only; --install also copies the maps into nevr's maps folder;\n"
        "          a game folder of --stand-in-install classifies against <out dir>\\stand_in, made from the corpus\n"
        "echo_play host-copy-census <corpus root> <out.tsv>   every stock level: mode, objectives, host copy verdict, blocking scripts\n"
        "echo_play export-session <corpus root> <stock level> <scratch dir> <game folder> [--force-replace-stock]\n"
        "echo_play export-session <corpus root> <stock level> <scratch dir> --stand-in-install\n"
        "echo_play export-ratchet <corpus root> <scratch dir> <game folder> <replacement_deltas.tsv>\n"
        "exit codes: 0 all passed, 1 failed checks or refused, 3 disk abort, 4 network-contact abort\n");
    return 2;
}

std::string narrow(const wchar_t* text) {
    std::string out;
    for (; *text != L'\0'; ++text) out += static_cast<char>(*text);
    return out;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (echo_play::is_dummy_game()) return echo_play::run_dummy_game(argc, argv);
    if (argc < 2) return usage();
    const std::wstring command = argv[1];

    if (command == L"selftest" && argc == 3) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        return echo_play::run_selftest(argv[2], self);
    }
    if (command == L"export-bench" && argc == 5) return echo_play::run_export_bench(argv[2], narrow(argv[3]), argv[4]);
    if (command == L"export" && argc == 6) {
        const std::filesystem::path out = argv[4];
        return echo_play::run_export_as(argv[2], narrow(argv[3]), narrow(out.stem().c_str()), {}, argv[5], out.parent_path());
    }
    if (command == L"export" && argc == 5) {
        std::fprintf(stderr, "echo_play export now needs the game folder as its last argument, to write a playable map; "
                             "the writer bench is echo_play export-bench.\n");
        return 2;
    }
    if (command == L"export-as" && argc == 8) {
        return echo_play::run_export_as(argv[2], narrow(argv[3]), narrow(argv[4]), narrow(argv[5]), argv[6], argv[7]);
    }
    if (command == L"export-as" && argc == 10 && std::wstring_view(argv[8]) == L"--submode") {
        return echo_play::run_export_as(argv[2], narrow(argv[3]), narrow(argv[4]), narrow(argv[5]), argv[6], argv[7], narrow(argv[9]));
    }
    if (command == L"host-copy-census" && argc == 4) return echo_play::run_host_copy_census(argv[2], argv[3]);
    if (command == L"export-host-copy" && (argc == 8 || (argc == 9 && std::wstring_view(argv[8]) == L"--install"))) {
        return echo_play::run_export_host_copy(argv[2], narrow(argv[3]), narrow(argv[4]), narrow(argv[5]), argv[6], argv[7], argc == 9);
    }
    if (command == L"export-edited" && argc == 7) {
        return echo_play::run_export_edited(argv[2], narrow(argv[3]), narrow(argv[4]), argv[5], argv[6]);
    }
    if (command == L"export-session" && argc == 6 && std::wstring_view(argv[5]) == L"--stand-in-install") {
        return echo_play::run_export_session_check_stand_in(argv[2], narrow(argv[3]), argv[4]);
    }
    if (command == L"export-session" && (argc == 6 || (argc == 7 && std::wstring_view(argv[6]) == L"--force-replace-stock"))) {
        return echo_play::run_export_session_check(argv[2], narrow(argv[3]), argv[4], argv[5], argc == 7);
    }
    if (command == L"export-ratchet" && argc == 6) return echo_play::run_export_ratchet(argv[2], argv[3], argv[4], argv[5]);
    if (command == L"--validate" && argc == 3) {
        echo::Result<echo_play::Batch> batch = echo_play::read_batch(argv[2]);
        if (!batch.has_value()) {
            print_diagnostics(batch.diagnostics());
            return 1;
        }
        std::printf("VALID %s: %zu rungs\n", batch.value().name.c_str(), batch.value().rungs.size());
        for (const echo_play::Rung& r : batch.value().rungs) {
            std::printf("  rung %-3s -level %-20s -gametype %-12s maps=%zu expect=%zu forbid=%zu\n", r.id.c_str(), r.level.c_str(),
                        r.gametype.c_str(), r.maps.size(), r.expect.size(), r.forbid.size());
        }
        return 0;
    }
    if (command == L"--check-real-install" && argc == 4) {
        const std::vector<echo::Diagnostic> problems = echo_play::check_real_install(argv[2], argv[3]);
        print_diagnostics(problems);
        if (problems.empty()) std::printf("REAL INSTALL OPT-IN ACCEPTED\n");
        return problems.empty() ? 0 : 1;
    }
    if (command != L"--batch" || argc < 3) return usage();

    fs::path              batch_file = argv[2];
    echo_play::RunOptions options;
    for (int i = 3; i < argc; ++i) {
        const std::wstring flag = argv[i];
        const bool         has_value = i + 1 < argc;
        if (flag == L"--install" && has_value) options.install_root = argv[++i];
        else if (flag == L"--out" && has_value) options.out_dir = argv[++i];
        else if (flag == L"--exe" && has_value) options.exe = argv[++i];
        else if (flag == L"--min-free-gb" && has_value) options.min_free_gb = std::wcstod(argv[++i], nullptr);
        else if (flag == L"--dry-run") options.dry_run = true;
        else if (flag == L"--no-loader") options.require_loader = false;
        else if (flag == L"--allow-real-install" && has_value) options.real_install_manifest = argv[++i];
        else if (flag == L"--maps-dir" && has_value) options.maps_dir = argv[++i];
        else if (flag == L"--poses" && has_value) options.poses_dir = argv[++i];
        else if (flag == L"--block-network") options.block_network = true;
        else return usage();
    }
    if (options.install_root.empty() || options.out_dir.empty()) return usage();

    echo::Result<echo_play::Batch> batch = echo_play::read_batch(batch_file);
    if (!batch.has_value()) {
        print_diagnostics(batch.diagnostics());
        return 1;
    }
    echo::Result<echo_play::BatchOutcome> run = echo_play::run_batch(batch.value(), options);
    if (!run.has_value()) {
        print_diagnostics(run.diagnostics());
        return 1;
    }
    const echo_play::BatchOutcome& outcome = run.value();
    const std::string              out = options.out_dir.string();
    if (outcome.stop == echo_play::BatchStop::NetworkContact) {
        std::printf("BATCH %s ABORTED: rung %s made network contact and was killed; no further rung was launched. Results in %s\n",
                    batch.value().name.c_str(), outcome.stopped_at.c_str(), out.c_str());
        return 4;
    }
    if (outcome.stop == echo_play::BatchStop::DiskLow) {
        std::printf("BATCH %s ABORTED: free disk space fell below the limit at rung %s. Results in %s\n", batch.value().name.c_str(),
                    outcome.stopped_at.c_str(), out.c_str());
        return 3;
    }
    std::printf("BATCH %s: %d failed checks; results in %s\n", batch.value().name.c_str(), outcome.failures, out.c_str());
    return outcome.failures == 0 ? 0 : 1;
}
