// game_maps_tests <scratch dir> [--mutants <a,b>]
// The editor's maps in the game's maps folder: no file of the player's is ever lost. Every case lists the made-up game
// folder and reads all of it before and after. Must fail with --mutants install-without-backup and take-out-any-map.
// The chosen export folder too: exported_files.hpp knows whose file lies there.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>

#include <windows.h>

#include <echo/distribution/exported_files.hpp>
#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/work_counters.hpp>

#include <miniz.h>

#include "scratch_guard.hpp"

namespace {

namespace fs = std::filesystem;
namespace dist = echo::dist;

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

void write(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

using Listing = std::map<std::string, std::string>;   // path -> bytes

Listing list(const fs::path& root) {
    Listing files;
    for (const auto& entry : fs::recursive_directory_iterator(root))
        files[echo::generic_path_utf8(entry.path().lexically_relative(root))] = entry.is_regular_file() ? read(entry.path()) : "<folder>";
    return files;
}

std::string map_bytes(const std::string& level, const std::string& body) {
    const std::string manifest = "{\n  \"format\": " + std::to_string(echo::kfclvl::format2::kFormatVersion) + ",\n  \"name\": \"" + level + "\",\n  \"level_hash\": \"" + level +
                                 "\",\n  \"body\": \"" + body + "\"\n}\n";
    mz_zip_archive    zip{};
    void*             data = nullptr;
    std::size_t       size = 0;
    if (!mz_zip_writer_init_heap(&zip, 0, 0) || !mz_zip_writer_add_mem(&zip, "manifest.json", manifest.data(), manifest.size(), 0) ||
        !mz_zip_writer_finalize_heap_archive(&zip, &data, &size)) std::abort();
    const std::string bytes(static_cast<const char*>(data), size);
    mz_free(data);
    mz_zip_writer_end(&zip);
    return bytes;
}

template <class T>
bool refused(const T& result, std::string_view code) {
    return !result.diagnostics().empty() && result.diagnostics().front().severity == echo::Severity::Blocking && result.diagnostics().front().code == code;
}

struct Game {
    fs::path root, maps, out;   // out: where the editor exports to, outside the game

    Game(const fs::path& scratch, const char* name) : root(scratch / name / "game"), maps(dist::maps_folder(root)), out(scratch / name / "exports") {
        // Nothing below may reach a real game, whatever the machine's settings say.
        const fs::path inside = maps.lexically_relative(scratch);
        if (inside.empty() || *inside.begin() == ".." || !scratch.is_absolute()) {
            std::printf("FAIL  the maps folder %s is outside the scratch folder; stopped\n", maps.string().c_str());
            std::exit(2);
        }
        write(root / "bin" / "win10" / "plugins" / "config.json", "{}");
        write(maps / "players_own.kfclvl", map_bytes("players_own", "theirs"));
        write(maps / ".testmap" / "theirs.kfclvl", "never touched");
        write(maps / "notes.txt", "never touched");
    }

    fs::path exported(const std::string& name, const std::string& body) const {
        const fs::path file = out / (name + ".kfclvl");
        write(file, map_bytes(name, body));
        return file;
    }
};

echo::Result<dist::GameInstall> install(const Game& game, const fs::path& file, std::string_view project = "D:/maps/a.emk2") {
    return dist::install_into_game(std::span(&file, 1), game.maps, project);
}
echo::Result<std::vector<fs::path>> put_in(const Game& game, const fs::path& file) { return dist::put_test_map_in(std::span(&file, 1), game.maps); }

// Everything that was there is still there with the same bytes, apart from `except`.
bool kept(const Listing& before, const Listing& after, const std::string& except = {}) {
    for (const auto& [path, bytes] : before) {
        if (path == except) continue;
        const auto now = after.find(path);
        if (now == after.end() || now->second != bytes) return std::printf("      lost or changed: %s\n", path.c_str()), false;
    }
    return true;
}

const std::string kMaps = "bin/win10/plugins/echomaps/maps/";
const std::string kTestFile = kMaps + "a0_ec_play_0.kfclvl";

void install_cases(const fs::path& scratch) {
    {
        const Game    game(scratch, "install");
        const Listing before = list(game.root);
        const auto    first = install(game, game.exported("arena", "one"));
        check(first.has_value() && first.value().backups.empty() && first.value().map == game.maps / "arena.kfclvl" && kept(before, list(game.root)),
              "a free name: the map goes into plugins/echomaps/maps and the files beside it stay");
        const auto again = install(game, game.exported("arena", "two"));
        check(again.has_value() && again.value().backups.empty() && read(game.maps / "arena.kfclvl") == map_bytes("arena", "two") &&
                  !fs::exists(game.maps.parent_path() / "backup"),
              "the same map's earlier export is replaced without a backup");

        write(game.maps / "arena.kfclvl", "changed by somebody since");
        const auto changed = install(game, game.exported("arena", "three"));
        check(changed.has_value() && changed.value().backups.size() == 1 && read(changed.value().backups[0].backup) == "changed by somebody since" &&
                  read(game.maps / "arena.kfclvl") == map_bytes("arena", "three"),
              "an own export that was changed since is backed up first");
    }
    {
        const Game        game(scratch, "foreign");
        const std::string theirs = map_bytes("arena", "a friend's");
        write(game.maps / "arena.kfclvl", theirs);
        const Listing before = list(game.root);
        const auto    installed = install(game, game.exported("arena", "ours"));
        const bool    one = installed.has_value() && installed.value().backups.size() == 1;
        check(one && read(installed.value().backups[0].backup) == theirs && installed.value().backups[0].backup.parent_path() == game.maps.parent_path() / "backup",
              "a foreign file with the same name is in the backup folder byte for byte");
        check(read(game.maps / "arena.kfclvl") == map_bytes("arena", "ours") && kept(before, list(game.root), kMaps + "arena.kfclvl"),
              "ours is in its place, and every other file stays");
        check(one && dist::put_map_back(installed.value().backups[0]).ok() && kept(before, list(game.root)), "put back: every file is as before");

        if (one) {
            write(game.maps / "arena.kfclvl", "newer");
            check(refused(dist::put_map_back(installed.value().backups[0]), "PLAY.MAP_CHANGED") && read(game.maps / "arena.kfclvl") == "newer",
                  "putting back never replaces a file that isn't the editor's");
        }
    }
    {
        const Game game(scratch, "no_backup");
        write(game.maps / "arena.kfclvl", "a friend's");
        write(game.maps.parent_path() / "backup", "a file where the folder should be");
        const Listing before = list(game.root);
        check(refused(install(game, game.exported("arena", "ours")), dist::kBackupFailed) && list(game.root) == before,
              "when the backup fails, nothing is replaced");
    }
}

// A map of two files whose second one the game still reads.
void all_or_nothing_case(const fs::path& scratch) {
    const Game     game(scratch, "two_files");
    const fs::path files[] = {game.exported("arena", "ours"), game.exported("arena_room", "ours")};
    write(game.maps / "arena.kfclvl", "a friend's");
    write(game.maps / "arena_room.kfclvl", "a friend's room");
    const Listing before = list(game.maps);
    const HANDLE  busy = CreateFileW((game.maps / "arena_room.kfclvl").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);

    std::vector<dist::MapBackup> left;
    const auto                   failed = dist::install_into_game(files, game.maps, "a", &left);
    Listing                      after = list(game.maps);
    after.erase("installed_by_echoconstruct.tsv");
    check(refused(failed, "PLAY.MAP_INSTALL") && after == before && left.empty(), "a file in use: the one before it is put back, and nothing else is left there");

    echo::perf::set_mutants("old-maps-not-put-back");
    const auto stuck = dist::install_into_game(files, game.maps, "a", &left);
    echo::perf::set_mutants("");
    CloseHandle(busy);
    check(refused(stuck, "PLAY.MAP_INSTALL") && left.size() == 1 && stuck.diagnostics().front().message.find(echo::path_utf8(left[0].backup)) != std::string::npos,
          "when that fails too, the message names the backup");
    check(left.size() == 1 && dist::put_map_back(left[0]).ok() && read(game.maps / "arena.kfclvl") == "a friend's", "and it can be put back from there");
}

void own_maps_case(const fs::path& scratch) {
    const Game     game(scratch, "own_maps");
    const fs::path backups = game.maps.parent_path() / "backup";
    fs::create_directories(backups);
    write(game.maps / "arena.kfclvl", "a friend's");
    std::vector<std::string> mine;
    for (int i = 0; i < 6; ++i) {
        const std::string number = std::to_string(i);
        mine.push_back(map_bytes("arena", number));
        check(install(game, game.exported("arena", number), "map " + number).has_value(), "another own map of the same name goes in");
    }
    std::vector<std::string> kept_maps;
    for (const auto& entry : fs::directory_iterator(backups))
        if (entry.path().extension() == ".kfclvl") kept_maps.push_back(read(entry.path()));
    const auto has = [&](const std::string& bytes) { return std::ranges::find(kept_maps, bytes) != kept_maps.end(); };
    check(kept_maps.size() == 4 && has("a friend's") && has(mine[2]) && has(mine[3]) && has(mine[4]), "kept: the friend's map and the last three of the own ones");

    write(game.maps / "arena.kfclvl", "a friend's");
    const auto again = install(game, game.exported("arena", "7"), "map 7");
    check(again.has_value() && again.value().backups.size() == 1 && read(again.value().backups[0].backup) == "a friend's" &&
              std::ranges::distance(fs::directory_iterator(backups), fs::directory_iterator()) == 5,
          "the same foreign map isn't backed up twice");
}

void exported_files_case(const fs::path& scratch) {
    const fs::path file = scratch / "exported" / "arena.kfclvl", list = scratch / "exported" / "list.tsv";
    check(dist::exported_by(list, file, "a") == dist::ExportedBy::Nobody, "a free place needs no question");
    write(file, "somebody's");
    check(dist::exported_by(list, file, "a") == dist::ExportedBy::Unknown, "a file this PC didn't note is unknown");
    check(dist::note_exported(list, std::span(&file, 1), "a").ok() && dist::exported_by(list, file, "a") == dist::ExportedBy::ThisMap &&
              dist::exported_by(list, file, "b") == dist::ExportedBy::AnotherMap,
          "noted: this map's own export, and another map's for any other");
    write(file, "replaced by hand");
    check(dist::exported_by(list, file, "a") == dist::ExportedBy::Unknown, "changed since: unknown again");
}

void test_map_cases(const fs::path& scratch) {
    {
        const Game game(scratch, "play");
        write(game.maps / "arena.kfclvl", map_bytes("arena", "a friend's"));
        const Listing before = list(game.root);
        const auto    in = put_in(game, game.exported("arena", "test"));
        const Listing during = list(game.root);
        check(in.has_value() && in.value().size() == 1 && during.contains(kTestFile) && kept(before, during), "the test map has a name of its own beside the player's map of that level");
        check(put_in(game, game.exported("arena", "test 2")).has_value(), "the next Play goes on after a crash");
        const auto manifest = dist::read_map_manifest(game.maps / "a0_ec_play_0.kfclvl");
        check(manifest.has_value() && manifest.value().find("\"name\": \"a0_ec_play_0\",\n  \"level_hash\": \"arena\",\n  \"body\": \"test 2\"") != std::string::npos,
              "and replaces the test map it left: the loader wants the file's name inside too, and the level stays");
        check(dist::take_test_maps_out(game.maps).ok() && list(game.root) == before, "taken out: the game folder is exactly as before");
        check(dist::take_test_maps_out(game.maps).ok() && list(game.root) == before, "taking out twice changes nothing");

        check(put_in(game, game.exported("arena", "test")).has_value(), "the test map is in again");
        {
            const HANDLE busy = CreateFileW((game.maps / "a0_ec_play_0.kfclvl").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            check(refused(dist::take_test_maps_out(game.maps), "PLAY.MAP_REMOVE"), "a test map the game still reads is reported");
            CloseHandle(busy);
        }
        check(dist::take_test_maps_out(game.maps).ok() && list(game.root) == before, "and the next call removes it");
    }
    {
        const Game game(scratch, "play_changed");
        check(put_in(game, game.exported("arena", "test")).has_value(), "the test map is in");
        write(game.maps / "a0_ec_play_0.kfclvl", "changed since");
        check(dist::take_test_maps_out(game.maps).ok() && read(game.maps / "a0_ec_play_0.kfclvl") == "changed since", "a test map that was changed since stays");
        check(put_in(game, game.exported("arena", "test 2")).has_value() && dist::take_test_maps_out(game.maps).ok(), "Play goes on");
        const Listing after = list(game.root);
        check(std::ranges::any_of(after, [](const auto& file) { return file.first.starts_with("bin/win10/plugins/echomaps/backup/a0_ec_play_0 ") && file.second == "changed since"; }),
              "and the changed file is in the backup folder");
    }
    {
        const Game game(scratch, "play_loses");
        write(game.maps / "000-arena.kfclvl", map_bytes("arena", "a friend's"));
        const Listing before = list(game.root);
        check(refused(put_in(game, game.exported("arena", "test")), "PLAY.PLAYER_MAP_WINS") && list(game.root) == before,
              "a player's map the game would load instead is named, and nothing changes");
        write(game.maps / "play_by_echoconstruct.tsv", "players_own.kfclvl\t1\t1\n..\\..\\config.json\t2\t1\n");
        check(dist::take_test_maps_out(game.maps).ok() && list(game.root) == before, "a list naming other files removes none of them");
    }
}

void link_case(const fs::path& scratch) {
    const Game     game(scratch, "link");
    const fs::path elsewhere = scratch / "link" / "elsewhere";
    fs::rename(game.maps, elsewhere);
    const std::wstring command = L"mklink /J \"" + game.maps.wstring() + L"\" \"" + elsewhere.wstring() + L"\" >nul";
    check(_wsystem(command.c_str()) == 0 && fs::exists(game.maps / "players_own.kfclvl"), "the maps folder is a link");
    const Listing  before = list(elsewhere);
    const fs::path map = game.exported("players_own", "ours");
    check(refused(install(game, map), "PLAY.MAPS_FOLDER_LINK") && refused(put_in(game, map), "PLAY.MAPS_FOLDER_LINK") && list(elsewhere) == before,
          "behind a link nothing is put in");
    write(elsewhere / "play_by_echoconstruct.tsv", "x\t1\t1\n");
    check(refused(dist::take_test_maps_out(game.maps), "PLAY.MAPS_FOLDER_LINK"), "and nothing is taken out");
    fs::remove(game.maps);
}

bool junction(const fs::path& link, const fs::path& target) {
    const std::wstring command = L"mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >nul";
    return _wsystem(command.c_str()) == 0;
}

// Last: from here on the whole process is a test copy.
void test_copy_case(const fs::path& scratch) {
    const Game    real(scratch / "outside", "real"), made_up(scratch / "copy", "made_up"), linked_bin(scratch / "copy", "linked_bin"), linked_maps(scratch / "copy", "linked_maps");
    const fs::path exe = fs::path("bin") / "win10" / "echovr.exe";
    for (const Game* game : {&real, &made_up, &linked_maps}) write(game->root / exe, "a game");
    fs::rename(linked_bin.root / "bin", scratch / "copy" / "linked_bin" / "unused");
    fs::rename(linked_maps.maps, scratch / "copy" / "linked_maps" / "unused");
    check(junction(linked_bin.root / "bin", real.root / "bin") && junction(linked_maps.maps, real.maps), "two games of the copy have a link to the real one");
    const Listing before = list(real.root);

    dist::mark_test_copy(scratch / "copy");
    write(made_up.maps / "arena.kfclvl", "somebody's");
    const auto put = install(made_up, made_up.exported("arena", "ours"));
    check(put.has_value() && read(made_up.maps / "arena.kfclvl") == map_bytes("arena", "ours") && put.value().backups.size() == 1 &&
              read(put.value().backups.front().backup) == "somebody's",
          "a test copy puts a map into the made-up game inside it, and backs up the one of that name");
    check(refused(install(real, real.exported("arena", "ours")), "SELFTEST_NO_GAME_WRITE"), "not into a game outside");
    const fs::path file = made_up.exported("arena", "ours");
    const auto     into = [&](const fs::path& maps) { return dist::install_into_game(std::span(&file, 1), maps, "D:/maps/a.emk2"); };
    check(refused(into(scratch / "copy" / ".." / "outside" / "real" / "game" / "bin" / "win10" / "plugins" / "echomaps" / "maps"), "SELFTEST_NO_GAME_WRITE"), "nor by way of ..");
    check(refused(into(linked_bin.maps), "SELFTEST_NO_GAME_WRITE"), "nor through a linked bin folder");
    check(refused(into(linked_maps.maps), "PLAY.MAPS_FOLDER_LINK"), "nor through a linked maps folder");
    check(!dist::move_map_to_old(real.maps / "players_own.kfclvl").has_value(), "and no map outside is moved away");
    check(list(real.root) == before, "the game outside is as it was");
    check(!dist::in_test_copy(scratch / "copy") && !dist::in_test_copy(scratch / "copy2" / "game") && !dist::in_test_copy({}), "the copy's own folder, one beside it and no folder aren't inside");
    fs::remove(linked_bin.root / "bin");
    fs::remove(linked_maps.maps);
}

// What the installed loader can load. Oculus' own game folder makes the loader's folder 93 characters long.
void test_what_loads(const Game& game) {
    const fs::path file = game.exported("arena", "x");
    const auto     maps_under = [](std::size_t folder) { return fs::path("C:/" + std::string(folder - 3, 'd')) / "maps"; };
    const auto     code = [&](std::size_t name, std::size_t folder, bool older) {
        const auto problem = dist::map_load_problem(file, std::string(name, 'm'), maps_under(folder), older);
        return problem ? problem->code : std::string();
    };
    check(code(31, 93, true).empty() && code(32, 93, true) == "PLAY.NAME_TOO_LONG", "with an older loader 31 characters fit into Oculus' own folder");
    check(code(dist::play_test_name(0).size(), 93, true).empty(), "Play's own name fits there");
    check(code(63, 93, false).empty() && code(63, 147, false).empty(), "with the new one every name fits, in a game folder of 120 characters too");
    check(code(12, 147, true) == "PLAY.FOLDER_TOO_DEEP" && code(1, 169, false) == "PLAY.FOLDER_TOO_DEEP", "a folder too deep is refused");

    const fs::path scripted = game.out / "scripted.kfclvl";
    write(scripted, map_bytes("scripted", "\", \"loader_min\": 3, \"y\": \""));
    const auto old_one = dist::map_load_problem(scripted, "scripted", maps_under(93), true);
    check(old_one && old_one->code == "PLAY.OLD_LOADER", "a map with scripts is refused with an older loader");
    check(!dist::map_load_problem(scripted, "scripted", maps_under(93), false), "and loads with the new one");
    write(game.out / "old.dll", "MZ no version");
    check(dist::is_older_map_loader(game.out / "old.dll") && !dist::is_older_map_loader(game.out / "none.dll"), "a loader that reports no API is an older one");
    wchar_t own_exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, own_exe, MAX_PATH);
    check(!dist::is_older_map_loader(fs::path(own_exe).parent_path() / "EvrMapLoader.dll"), "ours reports the one for scripts");

    const std::string line = "[EVR.MAPS] loader.cache.refused a0_ec_play_0.kfclvl overlay/x: cannot create C:\\a: the disk is full";
    check(dist::loader_refusal(line, "a0_ec_play_0.kfclvl") == "cannot create C:\\a: the disk is full" && dist::loader_refusal(line, "b.kfclvl").empty(),
          "the loader's reason is taken from its log, for the tested map only");
    check(dist::loader_refusal("loader.cache.refused a.kfclvl overlay/x_1: not listed in manifest.json", "a.kfclvl").empty(), "a question for a part too many is no refusal");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::printf("game_maps_tests <scratch dir> [--mutants <a,b>]\n"), 2;
    dist::forbid_game_launch();
    SetEnvironmentVariableW(L"ECHOMAPS_ROOT", nullptr);
    if (argc == 4 && std::string_view(argv[2]) == "--mutants") echo::perf::set_mutants(argv[3]);
    const fs::path scratch = fs::absolute(argv[1]).lexically_normal() / "game_maps_tests";
    if (!echo::test::claim_scratch(scratch)) return 2;

    const Game real(scratch, "real");
    write(real.root / "bin" / "win10" / "echovr.exe", "a game");
    const Listing before = list(real.root);
    const auto    guarded = install(real, real.exported("arena", "ours"));
    if (!refused(guarded, "SELFTEST_NO_GAME_WRITE") || !refused(put_in(real, real.exported("arena", "ours")), "SELFTEST_NO_GAME_WRITE") || list(real.root) != before) {
        std::printf("FAIL  a test could write into a folder with a game in it; stopped\n");
        return 2;
    }
    check(true, "a test can't write into a folder with a game in it");

    test_what_loads(Game(scratch, "loads"));
    install_cases(scratch);
    own_maps_case(scratch);
    exported_files_case(scratch);
    test_map_cases(scratch);
    link_case(scratch);
    all_or_nothing_case(scratch);   // it ends with no mutant set
    test_copy_case(scratch);
    fs::remove_all(scratch);
    std::printf(failures == 0 ? "PASS\n" : "FAILED: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
