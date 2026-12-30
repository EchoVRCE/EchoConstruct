#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <echo/foundation/primitives.hpp>
#include <echo/nevr/nevr_trust.hpp>

namespace echo::nevr {

std::filesystem::path default_nevr_root();                                   // %LOCALAPPDATA%\nevr\echovr; empty when unset
std::filesystem::path loader_root(const std::filesystem::path& nevr_root);   // <nevr_root>\echomaps; ECHOMAPS_ROOT not read

struct FileFacts { bool present = false; std::string sha256; std::string product_name, product_version; };  // VERSIONINFO strings
struct InstallRecord { bool present = false; std::map<std::string, std::string> values;   // nevr-install.txt key=value
                       std::string release, installed_sha256, backup, legacy; };
struct LegacyState { FileFacts dbgcore; bool dbgcore_is_ours = false; FileFacts old_plugin;   // BIN\plugins\EchoMapLoader.dll
                     std::vector<std::filesystem::path> bak_files; std::size_t old_map_count = 0;
                     bool old_root_present = false; bool bin_writable = false;
                     bool content_root_present = false; };   // <nevr_root>\content\echomaps: nevr refuses every content pack while it exists
enum class ConfigBlockState { Absent, Current, Stale, ForeignEntry, Unmergeable, NoFile };
struct ConfigState { ConfigBlockState plugin_block = ConfigBlockState::NoFile; bool pause_block = false;
                     std::optional<bool> update_enabled;   // the user's own update.enabled, when readable
                     std::string detail; };                // why Unmergeable / ForeignEntry, the lines to add by hand
struct HoldState { bool active = false; unsigned held_api = 0; std::string held_version, reason; };  // state\hold.txt (§4.4)
enum class NevrStatus { Absent, Installed, Broken };
struct NevrInstallState {
    NevrStatus    status = NevrStatus::Absent;
    FileFacts     host;          // BIN\BugSplat64.dll; nEVR iff product_name == "nEVR runtime"
    FileFacts     runtime;       // ROOT\nevr-runtime.dll
    InstallRecord record;
    LegacyState   legacy;
    FileFacts     plugin;        // ROOT\plugins\EchoMapLoader.dll
    bool          plugin_current = false;   // plugin.sha256 == bundled plugin's
    ConfigState   config;
    HoldState     hold;
};
// The folder holding echovr.exe, from a game folder given as the install root or as that bin\win10 folder itself.
std::filesystem::path game_bin_dir(const std::filesystem::path& game);
NevrInstallState detect_nevr(const std::filesystem::path& bin_dir, const std::filesystem::path& nevr_root,
                             const std::filesystem::path& bundled_plugin);

ConfigState         inspect_config(std::string_view yaml_text);                         // pure
Result<std::string> merge_plugin_block(std::string_view yaml_text);                     // pure; "" input = new file
Result<std::string> remove_plugin_block(std::string_view yaml_text);                    // pure
Result<std::string> merge_update_pause(std::string_view yaml_text, bool paused);        // pure; false removes our block
Status              validate_block_merge(std::string_view before, std::string_view after);

struct MapMigrationChoice {          // CLI: --move-maps | --copy-maps | --leave-maps ; --clean-old-root
    enum class Mode { Move, Copy, Leave } mode = Mode::Move;
    bool clean_old_root = false;
};
enum class PlanKind { Download, Backup, Copy, Move, Delete, ConfigEdit, RunInstaller, Note };
struct PlanItem { PlanKind kind = PlanKind::Note; std::string text;   // one sentence for the dialog / CLI
                  std::filesystem::path from, to; bool elevated = false; };
struct InstallPlan { std::vector<PlanItem> items; std::string nevr_plan_json;   // `pc plan` stdout, verbatim
                     bool needs_elevation = false; Status refusal; };            // refusal not ok -> nothing may run

struct RunResult { int exit_code = -1; std::string stdout_json; bool elevated = false;
                   bool profile_mismatch = false; };   // the elevated token's %LOCALAPPDATA% != the user's (§4.7 M3)
struct LocalSeams {
    std::function<Result<RunResult>(const std::filesystem::path& exe, const std::vector<std::wstring>& args,
                                    bool elevate)> run_installer;               // default: CreateProcess / ShellExecuteEx runas
    std::function<bool(std::wstring_view process_name)> process_running;       // default: Toolhelp32
    std::function<bool(const std::filesystem::path& dir)> dir_writable;         // default: create+delete probe file
    std::function<Status(const std::filesystem::path& file)> recheck_signed;    // default: Authenticode + package sha (m7)
};

enum class InstallAction { Install, Update, Repair, PluginOnly };
InstallPlan plan_install(InstallAction, const VerifiedPackage&, const NevrInstallState&, const MapMigrationChoice&,
                         const std::filesystem::path& bin_dir, const std::filesystem::path& nevr_root, const LocalSeams&);
enum class RollbackResult { NotNeeded, Done, NotDone };   // NotDone carries manual steps in `manual_steps`
struct InstallOutcome { Status status; std::filesystem::path journal; RollbackResult rollback = RollbackResult::NotNeeded;
                        std::vector<std::string> manual_steps; NevrInstallState after; };
InstallOutcome run_install(InstallAction, const VerifiedPackage&, const MapMigrationChoice&, const std::filesystem::path& bin_dir,
                           const std::filesystem::path& nevr_root, const std::filesystem::path& bundled_plugin,
                           const LocalSeams&);                                  // S1..S7 (§4.7)
Status deploy_plugin_only(const std::filesystem::path& bundled_plugin, const std::filesystem::path& nevr_root);
Status set_update_hold(const std::filesystem::path& nevr_root, const HoldState&);      // writes state\hold.txt + pause block
Status clear_update_hold(const std::filesystem::path& nevr_root);                      // removes both
bool   hold_can_end(const HoldState&, unsigned built_api);   // built_api >= held_api, or !active
enum class MapSource { Export, Migrated, Dropped };
// §3.4: rescans <loader_root>\maps and writes index.json atomically; `sources` names files the editor wrote.
Status write_maps_index(const std::filesystem::path& loader_root,
                        const std::map<std::string, MapSource>& sources /* file name -> source; others: Dropped */);
RollbackResult rollback(const std::filesystem::path& journal, bool dry_run, const LocalSeams&, std::vector<std::string>* lines);

}  // namespace echo::nevr
