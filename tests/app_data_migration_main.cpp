// The one-time move of the small app-data files from %LOCALAPPDATA%\EchoEditor to EchoConstruct.
// Runs in a fake LOCALAPPDATA under %TEMP%, never the real one.

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>

#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/app_data_migration.hpp>

namespace fs = std::filesystem;
using echo::AppDataMigrationOutcome;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL  %s\n", what.c_str());
    }
}

void write_file(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Relative path -> contents and write time; folders included. Byte-exact, so stronger than a hash.
using Manifest = std::map<std::string, std::string>;

Manifest manifest(const fs::path& root) {
    Manifest result;
    if (!fs::exists(root)) return result;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root)) {
        const std::string key = fs::relative(entry.path(), root).generic_string();
        result[key] = entry.is_directory() ? "<dir>" : read_file(entry.path()) + "@" + std::to_string(entry.last_write_time().time_since_epoch().count());
    }
    return result;
}

std::set<std::string> contents(const fs::path& root) {
    std::set<std::string> result;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) result.insert(read_file(entry.path()));
    }
    return result;
}

fs::path fresh_local_app_data(const std::string& name) {
    const fs::path folder = fs::temp_directory_path() / "echo_app_data_migration" / name;
    fs::remove_all(folder);
    fs::create_directories(folder);
    return folder;
}

const char* const kSmallFiles[] = {"echo_editor.ini", "echo_editor.ini.bak", "echo_editor_layout.ini", "echo_editor_play.ini",
                                   "Recovery/mpl_arena_a.autosave", "crashes/crash-20261020-101500.txt"};

fs::path corpus_of(const fs::path& lad) { return lad / "EchoEditor" / "corpus" / "0123" / "manifest_a"; }

// An EchoEditor folder shaped like a real user's: settings naming the extracted corpus by its absolute
// path, a Recovery autosave, a crash report, the corpus itself, a bake cache and logs.
void make_old_folder(const fs::path& lad) {
    const fs::path old = lad / "EchoEditor";
    write_file(old / "echo_editor.ini", "corpus=" + corpus_of(lad).string() + "\nrecent=D:\\levels\\a.echoproj\n");
    write_file(old / "echo_editor.ini.bak", "corpus=\n");
    write_file(old / "echo_editor_layout.ini", "[Window][Viewport]\nPos=0,0\n");
    write_file(old / "echo_editor_play.ini", "game=\n");
    write_file(old / "Recovery" / "mpl_arena_a.autosave", std::string(256 * 1024, 'r'));
    write_file(old / "crashes" / "crash-20261020-101500.txt", "old crash");
    const fs::path cache = corpus_of(lad).parent_path();
    fs::create_directories(cache);
    echo::dist::make_owned_dir(cache);
    write_file(corpus_of(lad) / "a.bin", "12345");
    write_file(cache / "complete.txt", "identity\n5 manifest_a/a.bin\n");
    write_file(old / "bake-cache" / "lightmap.bin", std::string(4096, 'b'));
    write_file(old / "logs" / "editor.log", "log");
    write_file(old / "bake.log", "bake");
}

void set_local_app_data(const fs::path& lad) {
    _wputenv_s(L"LOCALAPPDATA", lad.c_str());
    _wputenv_s(L"ECHO_APP_DATA", L"");   // the test runner's; it goes before LOCALAPPDATA
}

std::string with_readme_removed(Manifest m) {
    m.erase("README - settings moved to EchoConstruct.txt");
    std::string flat;
    for (const auto& [k, v] : m) flat += k + "=" + v + "\n";
    return flat;
}

std::string flat(const Manifest& m) { return with_readme_removed(m); }

void test_fresh_migration() {
    const fs::path lad = fresh_local_app_data("fresh");
    make_old_folder(lad);
    const Manifest old_before = manifest(lad / "EchoEditor");
    const echo::AppDataMigration moved = echo::migrate_app_data(lad);
    std::printf("timing: fresh migration of %zu small files (260 KB) took %.2f ms\n", moved.copied.size(), moved.milliseconds);
    check(moved.outcome == AppDataMigrationOutcome::Migrated, "a fresh machine migrates (" + moved.error + ")");
    for (const char* file : kSmallFiles) {
        check(fs::is_regular_file(lad / "EchoConstruct" / file) && read_file(lad / "EchoConstruct" / file) == read_file(lad / "EchoEditor" / file),
              std::string("fresh migration copies ") + file + " byte for byte");
    }
    check(moved.copied.size() == std::size(kSmallFiles), "exactly the small files are copied");
    check(!fs::exists(lad / "EchoConstruct" / "corpus") && !fs::exists(lad / "EchoConstruct" / "bake-cache") &&
              !fs::exists(lad / "EchoConstruct" / "logs") && !fs::exists(lad / "EchoConstruct" / "bake.log"),
          "the corpus, bake cache and logs are not copied");
    check(fs::is_regular_file(lad / "EchoConstruct" / echo::kAppDataMigratedMarker) && !fs::exists(lad / "EchoConstruct" / echo::kAppDataMigrationStaging),
          "the marker is written and the staging folder is gone");
    check(echo::resolve_app_data_root(lad) == lad / "EchoConstruct", "after the move the root is EchoConstruct");
    check(read_file(lad / "EchoConstruct" / "echo_editor.ini").find("corpus=" + corpus_of(lad).string() + "\n") != std::string::npos,
          "the copied settings keep the corpus's absolute path under EchoEditor");
    set_local_app_data(lad);
    check(echo::dist::check_corpus_ready(corpus_of(lad), echo::dist::corpus_cache_root(lad / "EchoConstruct", {})).ok(),
          "the corpus left in EchoEditor is still ready for the migrated editor");
    check(flat(manifest(lad / "EchoEditor")) == flat(old_before), "EchoEditor is unchanged by the fresh migration (bytes and write times)");
    check(manifest(lad / "EchoEditor").size() == old_before.size() + 1 &&
              read_file(lad / "EchoEditor" / "README - settings moved to EchoConstruct.txt").find("corpus folder here, did not move") != std::string::npos,
          "the only addition to EchoEditor is the README, which says the corpus stays");

    const echo::AppDataMigration again = echo::migrate_app_data(lad);
    std::printf("timing: start on a migrated machine took %.3f ms\n", again.milliseconds);
}

void test_interrupted_copy_retries() {
    const fs::path lad = fresh_local_app_data("interrupted");
    make_old_folder(lad);
    const Manifest old_before = manifest(lad / "EchoEditor");
    {
        const HANDLE held = CreateFileW((lad / "EchoEditor" / "echo_editor_play.ini").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        const echo::AppDataMigration stopped = echo::migrate_app_data(lad);
        CloseHandle(held);
        check(held != INVALID_HANDLE_VALUE && stopped.outcome == AppDataMigrationOutcome::Failed && !stopped.error.empty(),
              "a copy that cannot read a file fails (" + stopped.error + ")");
        check(echo::resolve_app_data_root(lad) == lad / "EchoEditor", "after a failed copy EchoEditor stays in use");
        check(!fs::exists(lad / "EchoConstruct" / echo::kAppDataMigratedMarker) && !fs::exists(lad / "EchoConstruct" / "echo_editor.ini"),
              "a failed copy writes no marker and places no settings");
    }
    const echo::AppDataMigration retried = echo::migrate_app_data(lad);
    check(retried.outcome == AppDataMigrationOutcome::Migrated && read_file(lad / "EchoConstruct" / "echo_editor_play.ini") == "game=\n",
          "the next start retries and migrates (" + retried.error + ")");

    // A run killed after placing the settings but before its marker: staging still there with a cut-short copy.
    fs::remove(lad / "EchoConstruct" / echo::kAppDataMigratedMarker);
    write_file(lad / "EchoConstruct" / echo::kAppDataMigrationStaging / "Recovery" / "mpl_arena_a.autosave", "rr");
    check(echo::resolve_app_data_root(lad) == lad / "EchoEditor", "a move killed before its marker leaves EchoEditor in use");
    const echo::AppDataMigration resumed = echo::migrate_app_data(lad);
    check(resumed.outcome == AppDataMigrationOutcome::Migrated && resumed.set_aside.empty() &&
              read_file(lad / "EchoConstruct" / "Recovery" / "mpl_arena_a.autosave") == read_file(lad / "EchoEditor" / "Recovery" / "mpl_arena_a.autosave") &&
              echo::resolve_app_data_root(lad) == lad / "EchoConstruct",
          "the retry after a killed move completes it without setting files aside (" + resumed.error + ")");
    check(flat(manifest(lad / "EchoEditor")) == flat(old_before), "EchoEditor is unchanged through the failed, killed and retried moves");
}

void test_migrated_machine_does_not_copy_again() {
    const fs::path lad = fresh_local_app_data("again");
    make_old_folder(lad);
    fs::remove(lad / "EchoEditor" / "echo_editor.ini");   // only Recovery, crashes and caches: nothing else pins EchoConstruct
    fs::remove(lad / "EchoEditor" / "echo_editor.ini.bak");
    check(echo::migrate_app_data(lad).outcome == AppDataMigrationOutcome::Migrated, "the first start migrates");
    fs::remove(lad / "EchoConstruct" / "Recovery" / "mpl_arena_a.autosave");   // the user restored it and it was cleared
    write_file(lad / "EchoConstruct" / "echo_editor_layout.ini", "[Window][Viewport]\nPos=10,10\n");
    write_file(lad / "EchoEditor" / "echo_editor_play.ini", "game=written by an old build\n");
    const Manifest construct_before = manifest(lad / "EchoConstruct");
    const echo::AppDataMigration again = echo::migrate_app_data(lad);
    check(again.outcome == AppDataMigrationOutcome::AlreadyDone && again.copied.empty(), "a migrated machine is not migrated again");
    check(manifest(lad / "EchoConstruct") == construct_before, "a migrated machine's EchoConstruct is not touched again");
    check(echo::resolve_app_data_root(lad) == lad / "EchoConstruct", "a migrated machine stays on EchoConstruct");
}

void test_stray_folder_merges() {
    const fs::path lad = fresh_local_app_data("stray");
    make_old_folder(lad);
    write_file(lad / "EchoEditor" / "crashes" / "crash-same-name.txt", "editor crash");
    write_file(lad / "EchoConstruct" / "crashes" / "crash-20261023-085901.dmp", "stray dump");
    write_file(lad / "EchoConstruct" / "crashes" / "crash-same-name.txt", "stray crash");
    write_file(lad / "EchoConstruct" / "echo_editor_layout.ini", "[Window][Viewport]\nPos=5,5\n");
    write_file(lad / "EchoConstruct" / "recompile_work" / "x.cpp", "work");
    const std::set<std::string> stray_before = contents(lad / "EchoConstruct");
    const Manifest              old_before = manifest(lad / "EchoEditor");
    check(echo::resolve_app_data_root(lad) == lad / "EchoEditor", "a stray EchoConstruct does not hide EchoEditor before the move");
    const echo::AppDataMigration moved = echo::migrate_app_data(lad);
    check(moved.outcome == AppDataMigrationOutcome::Migrated && moved.set_aside.size() == 2, "the stray folder is merged (" + moved.error + ")");
    const fs::path crashes = lad / "EchoConstruct" / "crashes";
    check(read_file(crashes / "crash-20261023-085901.dmp") == "stray dump" && read_file(crashes / "crash-20261020-101500.txt") == "old crash",
          "the stray crash and the copied crash sit side by side");
    check(read_file(crashes / "crash-same-name.txt") == "editor crash" && read_file(crashes / "crash-same-name.txt.before-migration") == "stray crash",
          "a stray crash with the same name is kept beside the copied one");
    check(read_file(lad / "EchoConstruct" / "echo_editor_layout.ini") == read_file(lad / "EchoEditor" / "echo_editor_layout.ini") &&
              read_file(lad / "EchoConstruct" / "echo_editor_layout.ini.before-migration") == "[Window][Viewport]\nPos=5,5\n",
          "the user's layout replaces the stray one, which is kept");
    const std::set<std::string> after = contents(lad / "EchoConstruct");
    bool all_kept = true;
    for (const std::string& bytes : stray_before) all_kept = all_kept && after.contains(bytes);
    check(all_kept, "no stray EchoConstruct file is clobbered");
    check(flat(manifest(lad / "EchoEditor")) == flat(old_before), "EchoEditor is unchanged by a merge into a stray folder");
}

bool has_code(const echo::Status& status, const std::string& code) {
    for (const echo::Diagnostic& d : status.diagnostics()) {
        if (d.code == code) return true;
    }
    return false;
}

void test_move_game_data_guard() {
    const fs::path lad = fresh_local_app_data("move_guard");
    make_old_folder(lad);
    check(echo::migrate_app_data(lad).outcome == AppDataMigrationOutcome::Migrated, "the guard machine migrates");
    set_local_app_data(lad);
    const Manifest         corpus_before = manifest(lad / "EchoEditor" / "corpus");
    echo::dist::ExtractProgress progress;
    const std::atomic<bool>     cancel{false};
    const echo::dist::MoveResult moved = echo::dist::move_corpus_cache(corpus_of(lad).parent_path(), {}, progress, cancel);
    check(moved.outcome == echo::dist::ExtractOutcome::Failed && has_code(moved.status, "SETUP.MOVE_LEFT_BEHIND") && !moved.old_removed,
          "Move game data refuses the corpus the migrated settings still read in EchoEditor");
    check(manifest(lad / "EchoEditor" / "corpus") == corpus_before && !fs::exists(lad / "EchoConstruct" / "corpus"),
          "the EchoEditor corpus is neither moved nor removed");
    check(!echo::dist::extract_root_for(lad / "EchoEditor", {}, {}).has_value(), "an extract folder inside EchoEditor is refused after the move");

    // Control: on a machine still rooted in EchoEditor the guard does not apply.
    const fs::path unmoved = fresh_local_app_data("move_guard_unmoved");
    make_old_folder(unmoved);
    set_local_app_data(unmoved);
    check(!echo::dist::in_left_behind_app_data(corpus_of(unmoved)), "the guard leaves an unmigrated EchoEditor to the editor");
}

}  // namespace

int main(int, char**) {
    test_fresh_migration();
    test_interrupted_copy_retries();
    test_migrated_machine_does_not_copy_again();
    test_stray_folder_merges();
    test_move_game_data_guard();
    std::error_code ec;
    fs::remove_all(fs::temp_directory_path() / "echo_app_data_migration", ec);
    std::printf("%s: %d checks, %d failed\n", g_failures ? "FAILED" : "PASSED", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
