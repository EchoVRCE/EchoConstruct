#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/headset_export.hpp>
#include <ui/play_job.hpp>

#include "shell.hpp"

namespace echo::shell {

struct SelftestArgs;

// Kept in echo_editor_play.ini in the user's settings folder; echo_editor.ini belongs to the shell and is rewritten whole.
struct PlaySettings {
    std::filesystem::path game;     // the Echo VR folder; empty = found automatically
    std::filesystem::path maps;     // self-tests only (never saved): a scratch ECHOMAPS_ROOT; empty = dist::maps_folder (the nevr root's echomaps\maps)
    std::string           author;
    std::filesystem::path export_dir;
    bool                  bake_before_play{true};   // off: Play ships the last bake or the original lighting unbaked
    bool                  allow_unbaked_movables{};   // on (experimental): with Bake before Play off, unbaked imports ship as movables
    bool                  full_rebake_on_export{};  // on: Export lights every surface again, not only the out-of-date ones
    bool                  stage_only{};   // --play-stage-only: Play exports and installs, never starts the game
    bool                  check_game_version{true};   // off: Play never asks about an echovr.exe that is not the tested build
    std::string           own_runtime;   // the evr::Installed::own_build the user said "Use it anyway" to
    std::string           launch_args;   // appended to every Play's command line; a map may add a few (dist::add_map_options)
};

PlaySettings&                  play_settings();
void                           save_play_settings();
void                           draw_bake_before_play();   // the setting's checkbox, saved on change
void                           draw_full_rebake_on_export();   // the setting's checkbox, saved on change
void                           draw_game_version_check_setting();   // Settings: "Don't check the game version"
void                           draw_unbaked_movables_setting();   // Settings: "Allow unbaked imports as movables (experimental)"
void                           draw_launch_args_setting(Shell&);   // Settings: global launch arguments and the project's additions
// Cancels a running Play or Export and waits for its worker; closes a game that Play started and takes the test out of it,
// or says in a message box that the game didn't close. The app calls it before returning from
// run: the worker reads function-local statics (the assembler's stages, the node catalogue) that
// are destroyed before the Play panel's own state, which would otherwise join it too late.
void                           stop_play_job();
void                           end_play_for_shutdown();   // Windows is ending: the same for a game that runs, without a word
std::string                    job_waits_for(Shell&);   // what a Play or Export asked for now waits for before it starts; empty: nothing
bool                           play_job_busy();   // a Play or Export is still working (it may be baking)
// How the last job ended; Failed when it was no Export. nullopt until it ends and the panel has read its last update.
std::optional<ui::ExportOutcome> last_export_outcome();
// Getting started's Play and Export rows, for the map open now: jobs that reached the game (Play) or wrote the map
// (Export), and whether the last one of that kind stopped short. A job ending after another map opened counts for none.
struct JobTally {
    u32  finished{};
    bool last_failed{};
};
JobTally                       job_tally(Shell&, ui::JobKind);
const std::filesystem::path&   game_folder();            // the valid setting, else the detected install, else empty
std::filesystem::path          detected_game_folder();   // runs discovery again: setting, Oculus libraries, default folders
const ui::GameDiscovery&       game_discovery();         // how game_folder() was found, a sentence per place looked
// FWR-34, self-test runs only: --selftest-no-game was given, so discovery has looked nowhere since start.
bool selftest_game_hidden();
std::filesystem::path          default_maps_folder();
// The game setup checks with their fixes: Echo VR, nevr-runtime and the map loader, which nevr's setup installs.
// The Play panel and the setup wizard both draw it.
void                           draw_install_setup(Shell&);
const std::vector<ui::PartCheck>& install_checks();      // cached; recomputed after refresh_install_checks()
void                           refresh_install_checks();
// The map name Export and Play use: the Level name, else the default for the open level.
std::string                    export_map_name(Shell&);
// Scripts and events are keyed by the session's map name. Export ships under `shipped`: when that differs, the map
// is renamed first (one undo step) so they move with it.
Status                         move_scripts_to_shipped_name(Shell&, const std::string& shipped);
// export_map_name without the copy, for the lists drawn every frame; valid until the name changes.
std::string_view               export_map_name_view(Shell&);
// What Export or Play of `map_name` tells the user about the stock level it replaces; empty when it replaces none.
std::string                    stock_replacement_notice(Shell&, ui::JobKind, std::string_view map_name);
void                           export_map(Shell&);   // File > Export: the file, the stock-replacement question, then the job
// The fix for the cause a failed Play named, from the issues it raised; null when no cause has a fix.
const char*                    play_failure_fix(std::span<const ui::Issue> raised);
// The Play panel's "Start from" choice the next Play uses (play.start sets it too); never saved.
ui::PlayStart&                 play_start_choice();   // defined in agent/ops_play_loop.cpp, beside the op that sets it

}  // namespace echo::shell
