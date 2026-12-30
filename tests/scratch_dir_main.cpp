#include "scratch_dir.hpp"
#include "scratch_guard.hpp"

#include <windows.h>

#include <process.h>
#include <stdlib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

unsigned long seq_of(const fs::path& dir) {
    const std::string name = dir.filename().string();
    return std::stoul(name.substr(name.find('-') + 1));
}

// Writes this process's id into the folder, holds it, and reads it back: a second instance sharing the
// folder overwrites or deletes the file in between. tools/par_check.ps1 runs two instances with --hold.
void witness(const fs::path& dir, int hold_ms) {
    const fs::path file = dir / "owner.txt";
    const std::string me = std::to_string(_getpid());
    std::ofstream(file, std::ios::binary) << me;
    std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
    check(read_file(file) == me, "after a " + std::to_string(hold_ms) + " ms hold the scratch file still names this process");
}

void layout_and_cleanup(int hold_ms) {
    std::printf("\nlayout: <temp>/emk2/<suite>/<pid>-<seq>, removed at scope exit\n");
    const std::string pid = std::to_string(_getpid());
    fs::path first, second;
    {
        const echo::test::ScratchDir a("scratch_dir_tests");
        const echo::test::ScratchDir b("scratch_dir_tests");
        first = a.path();
        second = b.path();
        check(a.path().parent_path() == fs::temp_directory_path() / "emk2" / "scratch_dir_tests", "the folder sits in <temp>/emk2/scratch_dir_tests: " + a.path().string());
        check(a.path().filename().string().rfind(pid + "-", 0) == 0, "its name starts with this process's id: " + a.path().filename().string());
        check(fs::is_directory(a.path()) && fs::is_directory(b.path()), "both folders exist");
        check(seq_of(b.path()) > seq_of(a.path()), "a second folder in one process takes the next sequence number");
        witness(a.path(), hold_ms);
    }
    check(!fs::exists(first) && !fs::exists(second), "both folders are gone once out of scope");
}

void taken_name_is_skipped() {
    std::printf("\na leftover folder with this process's next name (a reused pid) is skipped, not wiped\n");
    fs::path squatter;
    {
        const echo::test::ScratchDir probe("scratch_dir_tests");
        squatter = probe.path().parent_path() / (std::to_string(_getpid()) + "-" + std::to_string(seq_of(probe.path()) + 1));
    }
    fs::create_directories(squatter);
    std::ofstream(squatter / "marker.txt", std::ios::binary) << "dead run";
    {
        const echo::test::ScratchDir next("scratch_dir_tests");
        check(next.path() != squatter, "the new folder is not the leftover: " + next.path().filename().string());
    }
    check(read_file(squatter / "marker.txt") == "dead run", "the leftover's file is untouched");
    std::error_code ec;
    fs::remove_all(squatter, ec);
}

void stale_folders_are_reaped() {
    std::printf("\na crashed run's folder older than a week is reaped; a recent one is kept\n");
    const std::string suite = "scratch_dir_reap_" + std::to_string(_getpid());
    const fs::path suite_dir = fs::temp_directory_path() / "emk2" / suite;
    const fs::path stale = suite_dir / "999999-0";
    const fs::path recent = suite_dir / "999999-1";
    fs::create_directories(stale);
    fs::create_directories(recent);
    fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(24 * 8));
    { const echo::test::ScratchDir reaper(suite); }
    check(!fs::exists(stale), "the 8-day-old folder is removed");
    check(fs::exists(recent), "the recent folder is kept (its run may still be going)");
    std::error_code ec;
    fs::remove_all(suite_dir, ec);
}

void keep_on_request() {
    std::printf("\nECHO_KEEP_SCRATCH=1 keeps the folder for a post-mortem\n");
    fs::path kept;
    _putenv_s("ECHO_KEEP_SCRATCH", "1");
    {
        const echo::test::ScratchDir dir("scratch_dir_tests");
        kept = dir.path();
    }
    _putenv_s("ECHO_KEEP_SCRATCH", "");
    check(fs::is_directory(kept), "the folder survives its scope");
    std::error_code ec;
    fs::remove_all(kept, ec);
}

void keep_call_keeps() {
    std::printf("\nkeep() keeps the folder of a failing test\n");
    fs::path kept;
    {
        echo::test::ScratchDir dir("scratch_dir_tests");
        dir.keep();
        kept = dir.path();
    }
    check(fs::is_directory(kept), "the folder survives its scope");
    echo::test::remove_tree(kept);
}

std::string link_junction(const fs::path& junction, const fs::path& target) {
    const std::string mklink = "mklink /J \"" + junction.string() + "\" \"" + target.string() + "\" >nul";
    std::system(mklink.c_str());
    return junction.string();
}

// A fake-install junction must be unlinked, never followed: the sentinel it points at has to survive,
// whether the junction is inside the scratch folder or is the folder's own root.
void junction_is_not_followed() {
    std::printf("\ncleanup removes a junction without following it\n");
    const echo::test::ScratchDir outside("scratch_dir_tests");
    const fs::path sentinel_dir = outside.path() / "sentinel";
    fs::create_directories(sentinel_dir / "inner");
    std::ofstream(sentinel_dir / "inner" / "keep.txt", std::ios::binary) << "still here";

    fs::path inside_root;
    {
        const echo::test::ScratchDir scratch("scratch_dir_tests");
        inside_root = scratch.path();
        const fs::path junction = scratch.path() / "junction_to_install";
        link_junction(junction, sentinel_dir);
        check(fs::is_directory(junction / "inner"), "test setup: the junction reaches the sentinel folder");
    }
    check(!fs::exists(inside_root), "the scratch folder holding the junction is gone");
    check(read_file(sentinel_dir / "inner" / "keep.txt") == "still here", "the sentinel folder and its file survive the cleanup");

    const fs::path root_junction = outside.path() / "root_junction";
    link_junction(root_junction, sentinel_dir);
    check(fs::is_directory(root_junction / "inner"), "test setup: a junction to use as the root exists");
    echo::test::remove_tree(root_junction);
    std::error_code ec;
    check(!fs::exists(root_junction, ec), "a junction given as the root is unlinked");
    check(read_file(sentinel_dir / "inner" / "keep.txt") == "still here", "the sentinel survives when the junction is the root");
}

std::size_t count_files(const fs::path& dir) {
    std::error_code ec;
    std::size_t n = 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file(ec);
    return n;
}

void plant_files(const fs::path& dir) {
    fs::create_directories(dir / "CGSceneResourceWin10" / "0x1");
    for (const char* name : {"a.bin", "b.bin", "c.bin"}) {
        std::ofstream(dir / name, std::ios::binary) << name;
        std::ofstream(dir / "CGSceneResourceWin10" / "0x1" / name, std::ios::binary) << name;
    }
}

// A wiped corpus in miniature: `script_graph_tests --corpus <corpus>` gave a positional exe the
// corpus in its scratch slot, and the exe cleared it. --unguarded replays the old clearing so the
// survival check below is shown able to fail (registered as a MUSTFAIL run).
int incident_command_deletes_nothing(bool unguarded) {
    std::printf("\nthe incident command: a flag handed to a positional exe\n");
    const echo::test::ScratchDir outside("scratch_dir_tests");
    const fs::path corpus = outside.path() / "corpus_copy";
    plant_files(corpus);
    std::string exe = "script_graph_tests", flag = "--corpus", corpus_arg = corpus.string();
    char* argv[] = {exe.data(), flag.data(), corpus_arg.data()};
    check(!echo::test::positional_paths_ok(3, argv, 1, 2, ""), "\"--corpus <corpus>\" given to a positional exe is refused before anything runs");
    const fs::path scratch_slot = argv[2];
    if (unguarded) {
        fs::remove_all(scratch_slot);
        fs::create_directories(scratch_slot);
    } else {
        check(!echo::test::claim_scratch(scratch_slot, {fs::path(argv[1])}), "the corpus in the scratch slot is refused: it holds files and no marker");
    }
    check(count_files(corpus) == 6, "the corpus copy keeps all 6 files");
    return g_failures ? 1 : 0;
}

std::wstring short_form(const fs::path& path) {
    wchar_t text[MAX_PATH]{};
    const DWORD n = GetShortPathNameW(path.c_str(), text, MAX_PATH);
    return n > 0 && n < MAX_PATH ? text : L"";
}

// The extracted game files handed over as scratch. Asks kept_folder_conflict only, which reads
// names and touches no folder.
void owner_folders_are_refused(const fs::path& own) {
    for (const std::string folder : {"D:/games/types", "C:/data/echo-game-files", "D:/games/ready-at-dawn-echo-arena", "C:/Program Files/Oculus/Software/Software/ready-at-dawn-echo-arena"}) {
        std::string upper = folder, back = folder;
        for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        std::ranges::replace(back, '/', '\\');
        for (const std::string& form : {folder, folder + "/", folder + "/a/b", upper, upper + "/A/B", back, back + "\\a\\b", "\\\\?\\" + back + "\\a\\b"})
            check(!echo::test::kept_folder_conflict(form).empty(), "never a scratch folder: " + form);
        if (const std::wstring shorter = short_form(folder); !shorter.empty())
            check(!echo::test::kept_folder_conflict(shorter + L"\\a").empty(), "never a scratch folder: " + fs::path(shorter).string() + "\\a");
    }
    // A stand-in: a test makes no link to the user's own folders.
    const fs::path stand_in = own / "ready-at-dawn-stand-in", link = own / "link_to_game";
    fs::create_directories(stand_in / "bin");
    link_junction(link, stand_in);
    check(!echo::test::kept_folder_conflict(link / "bin").empty(), "never a scratch folder: a game folder reached through a junction");

    for (const char* folder : {"D:/", "D:/scratch", "D:/scratch/run", "D:/games/types/some_extract", "d:\\games\\TYPES\\a\\b", "D:/games/x/../types/a",
                               "C:/Program Files/Oculus/Software", "E:/Games/Software/ready-at-dawn-echo-arena/bin",
                               "C:/Program Files/Oculus/Software/Software", "E:/Games/Software/ready-at-dawn-lone-echo-2/_data", "C:/Users/Public/Documents/maps",
                               "C:/Users/Public/AppData/Local", "C:/Users/Public/AppData/Local/EchoConstruct/cache"})
        check(!echo::test::kept_folder_conflict(folder).empty(), std::string("never a scratch folder: ") + folder);
    for (const char* folder : {"D:/work/task/scratch", "D:/games/types2/run/x", "C:/data/echo-game-files2/run/x", "C:/Users/Public/AppData/Local/Temp/emk2/run_tests/1-0/x"})
        check(echo::test::kept_folder_conflict(folder).empty(), std::string("may be a scratch folder: ") + folder);
}

void scratch_guard_rules() {
    std::printf("\nscratch folders: cleared only when empty or marked, never at or around an input\n");
    const echo::test::ScratchDir outside("scratch_dir_tests");
    const fs::path corpus = outside.path() / "corpus";
    plant_files(corpus);

    const fs::path foreign = outside.path() / "foreign";
    plant_files(foreign);
    check(!echo::test::claim_scratch(foreign), "a folder holding files and no marker is refused");
    check(!echo::test::release_scratch(foreign), "and is not deleted at cleanup either");
    check(count_files(foreign) == 6, "the foreign folder keeps all 6 files");

    check(!echo::test::claim_scratch(corpus / "s7", {corpus}), "a scratch inside the corpus is refused");
    check(!fs::exists(corpus / "s7"), "and is not even created");
    check(!echo::test::claim_scratch(outside.path(), {corpus}), "a scratch that holds the corpus is refused");
    check(count_files(corpus) == 6, "the corpus keeps all 6 files");

    const fs::path data_root = outside.path() / "data_root";
    fs::create_directories(data_root);
    _putenv_s("ECHO_DATA_ROOT", data_root.string().c_str());
    check(!echo::test::claim_scratch(data_root / "out"), "a scratch inside ECHO_DATA_ROOT is refused");
    check(!echo::test::claim_scratch(data_root), "ECHO_DATA_ROOT itself is refused even while empty");
    _putenv_s("ECHO_DATA_ROOT", "");
    check(!echo::test::claim_scratch(corpus.root_path()), "a drive root is refused");
    owner_folders_are_refused(outside.path());

    const fs::path fresh = outside.path() / "fresh" / "s7";
    check(echo::test::claim_scratch(fresh, {corpus}) && echo::test::is_test_scratch(fresh), "an absent folder is made and marked");
    plant_files(fresh);
    check(echo::test::claim_scratch(fresh, {corpus}) && count_files(fresh) == 1, "a marked folder is emptied down to its marker");
    const fs::path empty = outside.path() / "empty";
    fs::create_directories(empty);
    check(echo::test::claim_scratch(empty) && echo::test::is_test_scratch(empty), "an empty unmarked folder is taken and marked");
    check(echo::test::release_scratch(fresh) && !fs::exists(fresh), "a marked folder is deleted at cleanup");

    const fs::path junction = outside.path() / "junction_scratch";
    link_junction(junction, corpus);
    check(!echo::test::claim_scratch(junction), "a junction given as the scratch is refused");
    check(count_files(corpus) == 6, "the folder the junction points at keeps all 6 files");
    check(!echo::test::input_exists(outside.path() / "no_such_corpus", ""), "a corpus path that does not exist is refused");
}

// The defect PAR removed, kept as tools/par_check.ps1's must-fail arm: a fixed folder in %TEMP% that
// a second instance shares and deletes.
int planted_fixed_path(int hold_ms) {
    std::printf("\nplanted defect: a fixed scratch folder\n");
    const fs::path dir = fs::temp_directory_path() / "emk2_par_fixed_scratch";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    witness(dir, hold_ms);
    fs::remove_all(dir, ec);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    int hold_ms = 0;
    bool fixed = false, unguarded = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--hold" && i + 1 < argc) hold_ms = std::stoi(argv[++i]);
        else if (arg == "--fixed") fixed = true;
        else if (arg == "--unguarded") unguarded = true;
        else {
            std::printf("usage: scratch_dir_tests [--hold <ms>] [--fixed] [--unguarded]\n");
            return 2;
        }
    }
    if (fixed) return planted_fixed_path(hold_ms);
    if (unguarded) return incident_command_deletes_nothing(true);
    layout_and_cleanup(hold_ms);
    taken_name_is_skipped();
    stale_folders_are_reaped();
    keep_on_request();
    keep_call_keeps();
    junction_is_not_followed();
    incident_command_deletes_nothing(false);
    scratch_guard_rules();
    std::printf("\nscratch_dir_tests: %s (%d failed)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
