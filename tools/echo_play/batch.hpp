#pragma once

// echo_play's launch-batch runner. A batch is a TSV file, one row per rung (one game process):
//
//   rung  level  gametype  maps  active  expect  forbid  hold_s  timeout_s  shots  observe  [flags  [testmap  [poses]]]
//
//   maps     comma-separated .kfclvl paths relative to the batch file, or "-"
//   active   "-" only: retired by A17 (the map -level names is the active one)
//   expect   comma-separated checks that must be seen: a marker id, or "text:<substring>"
//   forbid   checks that must not be seen, same form; "net_peer" is always forbidden
//   hold_s   seconds the game keeps running after "in_game" (screenshots are taken inside it)
//   timeout_s  seconds allowed to reach "in_game"
//   shots    comma-separated seconds after "in_game" to screenshot the game window, or "-"
//   observe  the written expected observation, for the person reading the results
//   flags    optional: "-" or comma-separated switches ADDED to the offline profile: "capturevp2",
//            "lobbyteam=1" or "lobbyteam=2" (-lobbyteam N, for the collision probe), nodes=, carried=;
//            anything else (-noovr included) refuses the batch
//   testmap  optional: "on" (the -testmap profile, needs the loader), "off" (rlay's -offline profile,
//            needs rlay.dll), or "-" for the run's default: on, or off under --no-loader
//   poses    a capturevp2 rung's pose files, required there: comma-separated file names in --poses
//            (fidelity\poses), staged joined in this order as plugins\EchoPoseRig\poses\<rung>.tsv and
//            named to the rig by ECHOPOSERIG_POSES=<rung>. The level never picks poses. "-" or absent
//            on every other rung. A capturevp2 rung's id is a file stem: letters, digits, '_' and '-'.
//
// Lines starting with '#' and blank lines are ignored.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/play.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo_play {

struct Check {
    std::string marker;   // a marker id, or empty when `text` is the check
    std::string text;
    std::string label() const { return marker.empty() ? "text:" + text : marker; }
};

struct Rung {
    std::string                        id;
    std::string                        level;
    std::string                        gametype;
    std::vector<std::filesystem::path> maps;
    std::vector<Check>                 expect;
    std::vector<Check>                 forbid;
    double                             hold_s = 20;
    double                             timeout_s = 90;
    std::vector<double>                shots;
    std::string                        observe;
    echo::u8                           extras = 0;   // echo::dist::OfflineExtra bits
    int                                lobby_team = 0;   // 1 or 2: -lobbyteam N; 0: not passed
    std::optional<bool>                testmap;      // empty = the run's default
    std::vector<std::string>           pose_files;   // capturevp2 rungs only; file names in RunOptions::poses_dir
    std::vector<std::string>           script_nodes; // flags nodes=A+B: the node classes its maps' graph DLLs bind
    std::vector<std::string>           carried_nodes;   // carriednodes=<Class>+<Class>, the classes the carried DLLs are host-loaded against
    std::map<std::string, std::vector<std::string>> dll_nodes;   // nodes@<asset>=<Class>+<Class>: one graph DLL's own classes, for a map with several
    std::vector<std::string>           carried_scripts; // flags carried=<asset>+<asset>: stock graph DLLs the map carries unchanged
};

// One graph DLL of a map, bound offline by `mod_load --host-load` (every engine-called slot, with
// poisoned out-parameters) before the game may bind it. DIAG_SCRIPT: L5's slot 50 AV'd at level load.
struct ScriptGateRow {
    std::string dll;
    bool        passed = false;
    std::string detail;
};
std::vector<ScriptGateRow> host_load_map_scripts(const std::filesystem::path& map, const std::vector<std::string>& node_classes,
                                                 const std::vector<std::string>& carried, const std::filesystem::path& work_dir,
                                                 const std::vector<std::string>& carried_nodes = {},
                                                 const std::map<std::string, std::vector<std::string>>& dll_nodes = {});

struct Batch {
    std::string       name;
    std::vector<Rung> rungs;
};

echo::Result<Batch> read_batch(const std::filesystem::path& file);

struct RunOptions {
    std::filesystem::path install_root;
    std::filesystem::path out_dir;
    std::filesystem::path exe;   // the dummy game for the runner's own tests; empty = echovr.exe
    bool                  dry_run = false;
    bool                  require_loader = true;
    double                min_free_gb = 20;
    echo::dist::SocketReader socket_reader;   // the selftest's stand-in tables; empty = the real ones
    // The deliberate opt-in to launch the real install under Program Files
    // (--allow-real-install <manifest>). Empty = such installs are refused. See check_real_install.
    std::filesystem::path real_install_manifest;
    // --maps-dir: a rung's map is <maps_dir>\<its file name> instead of its path next to the batch.
    std::filesystem::path maps_dir;
    // --poses: the rig's pose sources (fidelity\poses); the dry run checks every file a rig rung (one
    // with capturevp2) lists is there with pose rows, as tools\pose_rig\stage.ps1 -Batch stages them.
    std::filesystem::path poses_dir;
    // --block-network: kill the game (and stop the batch) on any non-loopback connection. Off by default:
    // an everyday install contacts its community server on every launch.
    bool block_network = false;
};

enum class BatchStop { Completed, DiskLow, NetworkContact };

struct BatchOutcome {
    int         failures = 0;
    BatchStop   stop = BatchStop::Completed;
    std::string stopped_at;   // the rung that stopped the batch
};

// Runs the rungs in order and writes <out_dir>/summary.tsv plus a folder per rung. With dry_run
// nothing is launched and nothing is refused up front: every launch precondition becomes a summary
// row (OK, FAIL, or PENDING for a step the launch procedure does just before the run: the real
// install's manifest and backup, staging the plugins and poses, moving rlay.dll), including each
// map's sha256 against MANIFEST.tsv beside it, the rig's pose files, the files staging will add or
// must back up, and the disk the batch needs; each map is then installed into its rung's own root. Network contact
// in any rung stops the whole batch: no later rung launches. Refuses when the batch cannot start
// (not a staging install, preflight, disk).
echo::Result<BatchOutcome> run_batch(const Batch&, const RunOptions&);

// A staging install carries this file at its root; the runner refuses any folder without it.
inline constexpr const char* kStagingMarker = "EMK2_STAGING.txt";

// The real install (under Program Files) is launched only with --allow-real-install <manifest>, and
// only when the manifest proves the backup step was done. The manifest is written BEFORE anything is
// staged, one row per file: "<sha256 hex>\t[<size>\t]<absolute path>". It must
//   - list only files of this install, including bin\win10\echovr.exe;
//   - for every listed file under bin\win10\plugins that no longer matches its hash (staging
//     replaced it) or is gone, have a backup at <manifest folder>\backup\<file name> that does.
// No marker file is written into the real install, so EMK2_STAGING.txt is not required there.
// Returns the refusals; empty = the opt-in is valid.
std::vector<echo::Diagnostic> check_real_install(const std::filesystem::path& install_root, const std::filesystem::path& manifest);

// Lower-case sha256 hex of a file's bytes; empty if it cannot be read.
std::string sha256_of_file(const std::filesystem::path& file);

// The deny rule (privacy_deny.txt): a line holding any of its tokens is never written or printed.
bool privacy_denied(std::string_view line);

// A game window's client size; 0 x 0 when there is no visible window.
struct WindowSize {
    int width = 0;
    int height = 0;
};

// Captures the largest visible window of `pid` to a 24-bit BMP, at the size it reports in `captured`.
// False if there is no window.
bool capture_window(unsigned long pid, const std::filesystem::path& bmp, WindowSize& captured);

// The one client size every launch captures at, and "1920x1080" for a size.
WindowSize  capture_size();
std::string size_text(WindowSize size);

// Keeps the largest visible window of `pid` at the one capture client size (tools/pose_rig/window_size.hpp),
// asking for it when the window differs. Returns the size found; `requested` says whether it asked.
WindowSize hold_capture_size(unsigned long pid, bool& requested);

// The dummy game: echo_play.exe copied to a fake install as echovr.exe, with ECHO_PLAY_DUMMY set.
bool is_dummy_game();
int  run_dummy_game(int argc, wchar_t** argv);

int run_selftest(const std::filesystem::path& scratch, const std::filesystem::path& self_exe);
// Export through the editor's own path: a stock level under a new name (every file, no stale
// reference to the old name), and the same level after save and reopen (every carried file still ships).
int run_export_session_check(const std::filesystem::path& corpus_root, const std::string& level, const std::filesystem::path& scratch,
                              const std::filesystem::path& install, bool force_replace_stock);
// The same check against a stand-in game install that ships the level's own stock rows from the corpus: what run_tests runs.
int run_export_session_check_stand_in(const std::filesystem::path& corpus_root, const std::string& level, const std::filesystem::path& scratch);
int run_export_ratchet(const std::filesystem::path& corpus, const std::filesystem::path& scratch, const std::filesystem::path& install,
                       const std::filesystem::path& deltas);
int run_export_bench(const std::filesystem::path& corpus_root, const std::string& level, const std::filesystem::path& out);
// A stock level exported the way the editor's Play does, as the custom map `map_name` under `parent`: an in-game
// rung's map without driving the editor's window. Writes <out_dir>/<map_name>.kfclvl. A non-empty `submode` marks the
// map payload or capture_point, as a combat map carrying that kit is.
int run_export_as(const std::filesystem::path& corpus_root, const std::string& level, const std::string& map_name,
                  const std::string& parent, const std::filesystem::path& install, const std::filesystem::path& out_dir,
                  const std::string& submode = {});
// A map edited through the editor's controller, then exported like run_export_as. `recipe` is template:<key> (a
// new map from data/templates/<key>.tsv) or respawn:<stock level> (every spawn point deleted, then the one-click
// Add spawn points). Refuses while validation has an error.
int run_export_edited(const std::filesystem::path& corpus_root, const std::string& recipe, const std::string& map_name,
                      const std::filesystem::path& install, const std::filesystem::path& out_dir);
// Stock sub-level `section` of `host` exported as a custom host family through the editor's Export job: the map
// <section><suffix> with copies of the host and its other sub-levels, each written to <out_dir>/<copy>.kfclvl.
// A game folder of kStandInInstall classifies against <out_dir>/stand_in, built from the corpus, not the game.
inline constexpr const char* kStandInInstall = "--stand-in-install";
// One row per stock level of registry/level_session_roles.tsv: its mode, objective components, sub-levels, and
// whether a host copy works or which stock scripts refuse it. Writes `out_tsv`; 0 when it was written.
int run_host_copy_census(const std::filesystem::path& corpus_root, const std::filesystem::path& out_tsv);
int run_export_host_copy(const std::filesystem::path& corpus_root, const std::string& host, const std::string& section,
                         const std::string& suffix, const std::filesystem::path& game_folder, const std::filesystem::path& out_dir,
                         bool copy_into_game = false);

}  // namespace echo_play
