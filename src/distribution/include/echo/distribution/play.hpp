#pragma once

// Export and Build & Play. Export writes one .kfclvl (kfclvl_format.hpp); Play installs that same
// file into the loader's maps folder and launches the game offline on it, so what the author tests
// is byte-for-byte what a player installs.
//
// The caller (the editor's controller) turns an assembled Package into a MapFile: this module may
// not see the document model (layers.txt), so it takes the artifacts as bytes and hashes.

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <map>
#include <vector>

#include <echo/distribution/game_script.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_roles.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::dist {

// ── Export (kfclvl_writer.cpp) ──────────────────────────────────────────────────────────────────

// A script's role: Add = a new script hash, Override = a stock script hash. A resource has no role
// of its own: the writer derives it from the StockIndex (D2c section 10.3).
enum class RowRole : u8 { Add, Override };

struct MapResource {
    u64                 type_hash{};
    u64                 resource_hash{};
    std::span<const u8> bytes;
};

struct MapScript {
    u64                 asset_hash{};
    std::span<const u8> dll;
    RowRole             role{RowRole::Add};
    // Set for one of the game's own scripts, also under other level names: the file then only names it. 0 otherwise.
    u64                              game_script{};
    std::vector<kfclvl::LevelRename> level_from;
    std::span<const u8>              program;   // a script of the map's own as data (docs/formats/client_script.md); it then ships no `dll`
};

struct MapFile {
    std::string              name;        // kfclvl::is_valid_map_name
    std::vector<std::string> gametypes;   // first = Play default
    std::string              parent{kfclvl::kParentLevelName};   // the parent level the map loads under
    std::string              author;
    std::string              version{"1"};
    std::string              made_with;   // "EchoConstruct <version>"; the manifest has no such key when empty
    std::vector<MapResource> resources;   // packing order within each package = this order
    std::vector<MapScript>   scripts;
    std::span<const u8>      thumbnail_png;
    std::string              title;         // info.json, with description and tags; written when any is set
    std::string              description;
    std::vector<std::string> tags;
    kfclvl::EngineLimits     engine_limits;   // written only when any() -- a normal map asks for nothing
    std::string              submode;         // "" | kfclvl::kSubmodePayload | kfclvl::kSubmodeCapturePoint

    // Format 2 (D2c; read only by the format-2 writer overloads below).
    std::vector<kfclvl::format2::ConfigRedirect> config_redirects;   // at most kMaxConfigRedirects
    std::string clone_source;             // the stock level the map was cloned from; empty = none
    bool        force_replace_stock{};    // the R4 acknowledgement (UI checkbox, --force-replace-stock)
};

// What a map file may say about itself (validate refuses more).
inline constexpr std::size_t kMaxThumbnailBytes = std::size_t{4} << 20;
inline constexpr u32         kMaxThumbnailSide = 2048;
inline constexpr std::size_t kMaxTitleLength = 64;
inline constexpr std::size_t kMaxAuthorLength = 127;
inline constexpr std::size_t kMaxVersionLength = 32;
inline constexpr std::size_t kMaxDescriptionLength = 1000;
inline constexpr std::size_t kMaxTags = 8;
inline constexpr std::size_t kMaxTagLength = 24;

struct PngSize {
    u32 width{};
    u32 height{};
};
// A PNG's size as its IHDR states it; nullopt when the bytes do not start as a PNG.
std::optional<PngSize> png_size(std::span<const u8> bytes);

class StockIndex;

// The .kfclvl bytes (format 2, D2c section 10.3). `scratch_dir` receives the engine package while it is
// built and is removed afterwards. Each resource's role comes from `stock`: a new key is an ADD,
// a stock key with the stock bytes is omitted, any other stock key ships under
// keys::override_alias and is listed in "overrides". A map named after a stock level needs
// force_replace_stock and is written with replaces_stock: true. A successful result carries the
// Warning diagnostics export_codes::kReplacesStock and kSessionHeld when they apply.
Result<std::vector<u8>> build_map_file(const MapFile&, const StockIndex& stock, const std::filesystem::path& scratch_dir);

// Lower-case letters, digits and _, starting with a letter, at most kMaxMapNameLength long.
std::string sanitized_map_name(std::string_view text);
// A map name of the project's own: its file name, else its level's, else the level's plus "_custom". Never a
// name `is_stock` knows unless the level's own plus "_custom" is one.
std::string derived_map_name(std::string_view project_stem, std::string_view level,
                             const std::function<bool(std::string_view)>& is_stock);
// build_map_file + write to `out_file`. The only .kfclvl producer: Export and Play both call it.
// On success the Status holds build_map_file's warnings.
Status write_map_file(const MapFile&, const StockIndex& stock, const std::filesystem::path& out_file);

// Diagnostic codes of the format-2 export. Refusals are Blocking; the two warnings are Issues.
namespace export_codes {
inline constexpr std::string_view kNoInstall = "UI.EXPORT.NO_INSTALL";
inline constexpr std::string_view kNoCorpus = "UI.EXPORT.NO_CORPUS";
inline constexpr std::string_view kNoRoster = "UI.EXPORT.NO_ROSTER";   // the editor's level tables are missing
inline constexpr std::string_view kReplacesStockNeedsAck = "UI.EXPORT.REPLACES_STOCK_NEEDS_ACK";
inline constexpr std::string_view kAliasCollision = "PLAY.EXPORT.ALIAS_COLLISION";
inline constexpr std::string_view kEmpty = "PLAY.EXPORT.EMPTY";
inline constexpr std::string_view kNoChanges = "PLAY.EXPORT.NO_CHANGES";
inline constexpr std::string_view kPackfileStockName = "PLAY.EXPORT.PACKFILE_STOCK_NAME";
inline constexpr std::string_view kCustomParent = "PLAY.EXPORT.CUSTOM_PARENT";
inline constexpr std::string_view kReplacesStock = "PLAY.EXPORT.REPLACES_STOCK";   // warning
inline constexpr std::string_view kSessionHeld = "PLAY.EXPORT.SESSION_HELD";       // warning
}  // namespace export_codes

// The warning for a map that replaces stock level `level` (R4), by scope.
inline std::string replaces_stock_warning(std::string_view level, levels::Scope scope) {
    std::string text = "This map replaces the stock level " + std::string(level) +
                       " whenever that level loads \xE2\x80\x94 for everyone who installs it";
    if (scope == levels::Scope::Load) text += " (also when it loads as part of other maps)";
    text += ".";
    if (scope == levels::Scope::Process) text += " This changes every match on any game that installs it.";
    return text;
}

// As above for a level whose session role the editor's role table does not record yet: the warning
// cannot promise less than the widest scope.
inline std::string replaces_stock_warning(std::string_view level, std::optional<levels::Scope> scope) {
    if (scope) return replaces_stock_warning(level, *scope);
    return replaces_stock_warning(level, levels::Scope::Play) +
           " Its role in a match is not recorded yet, so it may change every match on any game that installs it.";
}

// PLAY.EXPORT.SESSION_HELD (D2c section 10.5), for `count` changed files the session levels hold.
inline std::string session_held_warning(std::size_t count) {
    return "These " + std::to_string(count) +
           " changes apply only when the game is started for this map (-level <map>); on shared servers the stock files stay "
           "loaded. A server started for this map must restart before playing a different map.";
}

// A .kfclvl's manifest.json text. A file of any format but 2 is refused with the shared sentence
// (kfclvl::wrong_format_sentence) under KFCLVL.WRONG_FORMAT.
Result<std::string> read_map_manifest(const std::filesystem::path& kfclvl);

// Copies a zip and gives one text member what `change` makes of its text; the others move over as they are packed. An empty
// text stops it. On failure `to` is gone.
Status copy_zip_changed(const std::filesystem::path& from, const std::filesystem::path& to, const std::string& member,
                        const std::function<std::string(std::string)>& change);
// Writes kServerFileKey into a finished .kfclvl, PC or Quest. The file is replaced whole or stays as it was.
Status put_server_file_hash(const std::filesystem::path& kfclvl, const std::string& sha256);

// The graph DLLs a .kfclvl carries: member name (overlay/scripts/<asset>.dll) -> bytes.
Result<std::map<std::string, std::vector<u8>>> read_map_scripts(const std::filesystem::path& kfclvl);

// Every resource a .kfclvl's packages mount, decompressed: (type, name) -> bytes. A changed stock
// resource is keyed by its alias, as shipped (manifest.json "overrides" maps the stock name to it).
using MapRows = std::map<std::pair<u64, u64>, std::vector<u8>>;
Result<MapRows> read_map_rows(const std::filesystem::path& kfclvl);

enum class Digest { Md5, Sha256 };
std::string digest_hex(Digest, std::span<const u8>);   // lowercase hex


// ── Build & Play (play.cpp) ─────────────────────────────────────────────────────────────────────

inline constexpr std::string_view kEchoVrMd5 = "caa05ee3bca2f5df0809994e93e2cc05";

std::filesystem::path game_exe(const std::filesystem::path& install_root);   // bin\win10\echovr.exe
// The install root for a game folder given as the root, its bin folder or bin\win10 itself: the one
// folder every consumer joins bin\win10 to. Empty when none of the three holds echovr.exe.
std::filesystem::path game_root(const std::filesystem::path& game_folder);
std::filesystem::path r14_log_dir(const std::filesystem::path& install_root);

// nEVR's root, %LOCALAPPDATA%\nevr\echovr (nevr_layout.hpp): config.yaml, plugins\, the runtime and content\.
Result<std::filesystem::path> nevr_root_folder();
// <nevr_root>\plugins\EchoMapLoader.dll, the copy nEVR loads.
std::filesystem::path nevr_plugin_dll(const std::filesystem::path& nevr_root);

// The loader's own folder (LROOT: maps, cache, log, index.json): %ECHOMAPS_ROOT% when set, else
// <nevr root>\echomaps (outside content\, which nevr reads as content packs).
Result<std::filesystem::path> default_loader_root();

// Where the loader reads maps, and where Export, Install and Play write them: <loader root>\maps.
// `root_override` (the launch-batch runner and self-tests, passed to the game as ECHOMAPS_ROOT) replaces
// the loader root. `install_root` no longer takes part. Empty when there is no loader root at all.
std::filesystem::path maps_folder(const std::filesystem::path& install_root, const std::filesystem::path& root_override = {});

// What Play needs from nEVR: a nEVR host (bin\win10\BugSplat64.dll whose ProductName is "nEVR runtime"),
// <root>\nevr-runtime.dll, our plugin in <root>\plugins with API major kfclvl::kLoaderApiVersion, and the
// editor's managed plugin block in <root>\config.yaml.
struct NevrPlayParts {
    bool               host = false;
    std::string        host_version;     // ProductVersion of the nEVR host
    bool               runtime = false;
    std::string        runtime_version;  // ProductVersion of nevr-runtime.dll
    bool               plugin = false;
    std::optional<u32> plugin_api;
    bool               plugin_entry = false;
    bool               update_paused = false;   // EchoConstruct holds self-update back: Play adds -no-update
};
NevrPlayParts inspect_nevr_for_play(const std::filesystem::path& install_root, const std::filesystem::path& nevr_root);
// The editor's block (nevr_local.hpp merge_plugin_block) is present, closed, and enables EchoMapLoader.
bool has_managed_plugin_entry(std::string_view config_yaml);
// A VERSIONINFO string (L"ProductName", L"ProductVersion") of a PE file; empty when it has none.
std::string version_info_string(const std::filesystem::path& file, std::wstring_view key);

// Whether this echovr.exe has what Play needs from it: the bytes at every site the map loader hooks,
// calls or rewrites (loader/common/hook_sites.hpp, the table the loader itself verifies) and the PE
// timestamp -testmap requires. Patches anywhere else in the exe pass. `readable` is false when the
// file is missing or not a 64-bit PE image.
struct GameVersionCheck {
    bool                     readable = false;
    std::vector<std::string> differences;   // one line per differing site: where, and what stops working
    bool ok() const { return readable && differences.empty(); }
};
GameVersionCheck check_game_version(const std::filesystem::path& exe);

struct PreflightOptions {
    // False for the runner's dummy-exe dry run, and for a Play whose panel already asked about an
    // echovr.exe that differs at the loader's sites (or the player turned the check off in Settings).
    bool check_game_version = true;
    bool require_loader = true;  // false for a control rung without the plugin: nEVR is still required
    // TEST-ONLY: when set, the GAME_RUNNING check counts only an echovr.exe process whose full
    // image path is inside this directory tree, so two test runs' own dummy games -- each under
    // its own fake install, possibly two different agents on the same machine -- do not refuse
    // each other. Unset (the default) is the PRODUCT behaviour a real Play always gets: refuse if
    // ANY echovr.exe process exists anywhere, which is the point of the check.
    std::optional<std::filesystem::path> running_check_scope;
    std::filesystem::path                nevr_root;   // empty = nevr_root_folder(); last, so positional initializers keep working
    bool                                 needs_nevr = true;   // the launch-batch runner's profile; the editor's Play runs on EVR-Runtime
};

// echovr.exe present and passing check_game_version; nEVR installed (NO_NEVR); our plugin in nEVR's plugins
// folder with an API version kfclvl accepts (NO_PLUGIN) and listed in config.yaml (NO_PLUGIN_ENTRY); no
// echovr.exe running (see PreflightOptions::running_check_scope for the test-only narrowing of that last check).
Status preflight(const std::filesystem::path& install_root, const PreflightOptions& = {});

// The loader's API version (major FileVersion of its VERSIONINFO), or nothing if it has none.
std::optional<u32> loader_api_version(const std::filesystem::path& dll);

// The installs below create `maps_dir` (and its parents) when it is missing. When Windows will not let the
// editor write there they refuse with PLAY.MAPS_FOLDER, saying what to do. Once game_launch_forbidden(),
// they refuse SELFTEST_NO_GAME_WRITE for a folder with an echovr.exe in it or above it, so a self-test
// never writes where a game (real or a test dummy) would load it; it stages into a scratch ECHOMAPS_ROOT.

// Copies the file to <maps_dir>\<name>.kfclvl, replacing an older copy of the same map.
Result<std::filesystem::path> install_map_file(const std::filesystem::path& kfclvl,
                                               const std::filesystem::path& maps_dir);
// The same for a map and the files it loads with (a custom host family). The path of the first file's copy.
Result<std::filesystem::path> install_map_files(std::span<const std::filesystem::path> files,
                                                const std::filesystem::path& maps_dir);

// Build & Play's install (D2c section 10.6, packet P3b): clears <maps_dir>\.testmap\ as clear_test_maps()
// does and copies the file there as <name>.kfclvl. Under -testmap the loader
// indexes only that folder, so Play always tests this file and never installs it for normal launches.
Result<std::filesystem::path> install_test_map_file(const std::filesystem::path& kfclvl,
                                                    const std::filesystem::path& maps_dir);
// The same for a map and the files it loads with (a custom host family): the folder is cleared once and
// every file copied in. The path of the first file's copy.
Result<std::filesystem::path> install_test_map_files(std::span<const std::filesystem::path> files,
                                                     const std::filesystem::path& maps_dir,
                                                     std::vector<std::filesystem::path>* moved = nullptr);
// Leaves no .kfclvl in <maps_dir>\.testmap, the folder a test launch reads (a missing folder is already clear). A copy
// Play staged there and nobody changed since is deleted; anything else is somebody's map and moves to
// moved_maps_folder(), its new path added to `moved`.
Status clear_test_maps(const std::filesystem::path& maps_dir, std::vector<std::filesystem::path>* moved = nullptr);
// "Moved by EchoConstruct" beside the maps folder, which no loader reads.
std::filesystem::path moved_maps_folder(const std::filesystem::path& maps_dir);

// The maps folder as the loader will see it (D2c section 10.7): each <maps_dir>\*.kfclvl
// (never .testmap) read by its manifest. Files the loader refuses and same-level files it will not
// install are listed; nothing else is. A missing folder scans empty.
struct RefusedMap {
    std::filesystem::path file;
    std::string           reason;   // the sentence the loader shows (kfclvl::wrong_format_sentence for format 1)
};
struct ShadowedMaps {
    std::string                        level;    // the manifest "name" the files share
    std::filesystem::path              winner;   // the file the loader installs
    std::vector<std::filesystem::path> losers;   // not installed at all
};
struct MapsScan {
    std::vector<RefusedMap>   refused;
    std::vector<ShadowedMaps> shadowed;
    bool                      empty() const noexcept { return refused.empty() && shadowed.empty(); }
};
MapsScan scan_maps_folder(const std::filesystem::path& maps_dir);

// The index in `files` (bare file names) of the file the loader installs for their shared level:
// kfclvl::format2::pick_precedes, the rule loader/test/fixtures/pick_order.tsv pins. 0 when empty.
std::size_t pick_winner(std::span<const std::wstring> files);

// Moves `file` into <its folder>\old\, replacing a file of that name there.
Result<std::filesystem::path> move_map_to_old(const std::filesystem::path& file);

// Rules preset -> -gametype: Arena -> echo_arena, Combat -> echo_combat, anything else -> Social_2.0.
std::string_view gametype_for_preset(std::string_view preset);

// What Play launches for the map `map_name` (D3). The game loads a stock sub-level only inside its host
// (mpl_lobby_b_arena under mpl_lobby_b2), so Play of one launches the host with the host's gametype; the
// map, installed as the replacement of that sub-level, is live from the host's load of it. Any other map
// launches itself with `gametype`. Refuses a level whose host is not a stock level.
struct PlayTarget {
    std::string level;
    std::string gametype;
};
Result<PlayTarget> play_target(std::string_view map_name, std::string_view gametype);
// The gametype a stock host runs under: echo_combat below the war room, else Social_2.0.
std::string_view host_gametype(u64 host);
// Play of a custom host family (ui::HostCopyPlan) launches the host copy with its stock host's gametype.
Result<PlayTarget> host_copy_play_target(std::string_view host_copy, std::string_view stock_host);

// Extra switches a launch may ADD to the offline profile, and no others: a bit per switch, so a
// value outside the whitelist cannot be represented. -capturevp2 gives the flat window the view the
// ground-truth frames were taken with. -noovr is deliberately absent: with it the DEMO login
// retries forever and the level never loads.
enum OfflineExtra : u8 { kOfflineCaptureVp2 = 1u << 0 };
// "capturevp2" -> its bit; 0 for anything else.
u8 offline_extra_from_name(std::string_view name);

// Self-tests never start or write into the real game: once forbidden, launch_game, Play's staging and the
// loader install refuse for the rest of the process, and a folder saved in Settings is the only place game
// discovery looks (with nothing saved it searches as usual, so an export can read the game's stock index).
void forbid_game_launch() noexcept;
bool game_launch_forbidden() noexcept;

// A copy for usability tests (test_copy.txt beside the exe): the game is never found or started, and no headset,
// installer or online folder is reached. Implies forbid_game_launch(). The one exception is a made-up game inside
// `own_folder`, the folder with test_copy.txt: an export may put its map there.
inline constexpr const char* kTestCopyRefusal = "This is a test copy: it can't start Echo VR, change the game or put a map online.";
void mark_test_copy(const std::filesystem::path& own_folder);   // at start-up, before any thread asks
bool test_copy() noexcept;
// This is a test copy and `path`, with every link on the way resolved, lies inside its own folder.
bool in_test_copy(const std::filesystem::path& path);

// The Quest export's write guard (QUEST_EXPORT_DESIGN §9.3): true when `dir` is one of `roots` or inside one, or
// one of the always-guarded Quest roots (ECHO_QUEST_CORPUS, ECHO_QUEST_PACKAGES) when they are set. Paths compare
// weakly canonical and case-insensitively, so another spelling or a junction does not slip past. An empty root is
// ignored; a `dir` that cannot be resolved counts as inside.
bool inside_quest_data(const std::filesystem::path& dir, std::span<const std::filesystem::path> roots);
// True when `dir` or a folder above it holds an echovr.exe (a test install's dummy included), or `dir` cannot be
// resolved: no export output may ever land in a game install.
bool inside_game_folder(const std::filesystem::path& dir);

struct LaunchRequest {
    std::filesystem::path install_root;
    std::string           level;
    std::string           gametype;
    std::filesystem::path maps_root;    // passed to the game as ECHOMAPS_ROOT; empty = not set
    std::filesystem::path exe;          // empty = game_exe(install_root); the dry run's dummy otherwise
    u8                    extras{};     // OfflineExtra bits, appended after the offline profile
    bool                  testmap = true;   // a test launch: ECHOMAPS_TESTMAP=1, the loader reads only maps\.testmap
    bool                  no_update = false;   // -no-update, while EchoConstruct holds nEVR's self-update back
    std::string           pose_set;         // passed as ECHOPOSERIG_POSES (the rig rung's id); empty = not set
    // 1 or 2 appends -lobbyteam N (the collision probe needs a teamed player); 0 never passes it.
    int                   lobby_team = 0;
    // The game dies with the launcher: when the last handle to its job closes (the runner exits or is
    // killed), Windows ends the whole tree. The test runner sets it; a player's game outlives the editor.
    bool                  kill_on_close = false;
    // The player's own launch arguments (parse_launch_arguments), appended after the editor's, each quoted.
    std::vector<std::string> user_args;
    // On (Play with EVR-Runtime): the game signs in with the player's own account, so no host is pointed at this PC.
    bool player_sign_in = false;
};

// A Play settings "Launch arguments" field split the way the game's command line splits it: on spaces and
// tabs, with double quotes grouping. Refuses control characters, an unbalanced quote and a NUL
// (PLAY.LAUNCH_ARGS). The game is started by CreateProcess, never through a shell, so nothing else is special.
Result<std::vector<std::string>> parse_launch_arguments(std::string_view text);

// The options a map file may bring along, since somebody else may have made it: -noovr, -windowed and -capturevp2.
// Takes everything else out of `args` and returns it.
std::vector<std::string> take_out_unsafe_map_options(std::vector<std::string>& args);

// Adds the map's allowed options to this PC's `args`, none twice. Returns the map's options that will not be used: neither
// allowed nor among this PC's own.
std::vector<std::string> add_map_options(std::vector<std::string>& args, std::vector<std::string> of_map);

// The variables a launch adds to the inherited environment: ECHOMAPS_ROOT and ECHOPOSERIG_POSES
// when the request sets them, and ECHOMAPS_TESTMAP=1 for a test launch.
std::vector<std::pair<std::wstring, std::wstring>> launch_environment(const LaunchRequest&);

// plugins\rlay.dll is in the install (the launch-batch runner's control rungs still ask).
bool rlay_installed(const std::filesystem::path& install_root);

// One profile, nEVR's: -region usc -offline -windowed -level <level> -gametype <gametype> and the loopback
// login/config/serverdb/servermanager hosts, then -no-update during a hold, -capturevp2 and -lobbyteam when
// asked, then the player's own arguments. -testmap is never passed: a test launch is ECHOMAPS_TESTMAP=1 in
// the environment. Nothing else is ever passed: -noovr swaps in the DEMO login, which retries forever and
// never loads the level (L0 run 2), and the engine drops the whole line at a switch nothing registered.
std::wstring launch_arguments(const LaunchRequest&);

// One process, named so that it cannot be mistaken for another: a pid alone is reused once its process
// ends, and every copy of the game has the same exe name. `created` is the start time in FILETIME ticks.
struct ProcessIdentity {
    u32          pid = 0;
    u64          created = 0;
    std::wstring image;   // the full path of the running exe
};
std::optional<ProcessIdentity> identify_process(void* process);   // nothing when any part cannot be read
// The handle's process is the recorded one: the same pid, start time and exe path. An empty record is no one.
bool is_same_process(const ProcessIdentity& recorded, void* process);
void set_identity_check_off_for_test(bool off) noexcept;   // must-fail lever: every process reads as the recorded one

// A running game. Move-only; the destructor closes the handles but does not kill the process, unless it was
// launched with kill_on_close and holds the last handle to the job.
// The game runs in a job object of its own, so every process it starts is in the job too: the
// network guard watches all of them and kill() ends all of them.
// Only launch_game makes one that holds a process, so kill() can only ever reach a game the editor started.
class GameProcess {
public:
    GameProcess() = default;
    GameProcess(GameProcess&&) noexcept;
    GameProcess& operator=(GameProcess&&) noexcept;
    GameProcess(const GameProcess&) = delete;
    GameProcess& operator=(const GameProcess&) = delete;
    ~GameProcess();

    u32                pid() const noexcept { return identity_.pid; }
    u64                created() const noexcept { return identity_.created; }   // the process's start, as a FILETIME
    bool               running() const;
    std::optional<u32> exit_code() const;   // nothing while running
    // Ends the game and every process it started, then waits up to 10 s for all of them to be gone. Refuses
    // (false, nothing ended) when the process is no longer the one launched (is_same_process); false too
    // when something in the tree outlived the wait.
    bool               kill();
    // The live processes of the game's tree (the game first while it runs); nothing if unreadable.
    std::optional<std::vector<u32>> tree() const;
    std::chrono::steady_clock::time_point started() const noexcept { return started_; }

private:
    friend Result<GameProcess> launch_game(const LaunchRequest&);
    GameProcess(void* process, void* job, ProcessIdentity identity, std::chrono::steady_clock::time_point started)
        : process_(process), job_(job), identity_(std::move(identity)), started_(started) {}

    void*                                 process_ = nullptr;
    void*                                 job_ = nullptr;
    ProcessIdentity                       identity_;
    std::chrono::steady_clock::time_point started_{};
};

// cwd = <install>\bin\win10; the environment is inherited plus launch_environment(request). Refuses a level, gametype or map name outside [A-Za-z0-9_.], and a pose set outside [A-Za-z0-9_-].
Result<GameProcess> launch_game(const LaunchRequest&);

// One row of the TCP or UDP owner tables. Addresses are in network byte order (IPv4 in the first
// four bytes); ports are host order.
struct SocketRow {
    bool               udp = false;
    bool               v6 = false;
    u32                pid = 0;
    u32                state = 0;   // MIB_TCP_STATE_*; 0 for UDP
    std::array<u8, 16> local{};
    u16                local_port = 0;
    std::array<u8, 16> remote{};
    u16                remote_port = 0;
};

// The TCP and UDP tables, IPv4 and IPv6. Nothing when any of the four cannot be read.
std::optional<std::vector<SocketRow>> read_socket_tables();
using SocketReader = std::function<std::optional<std::vector<SocketRow>>()>;

// Findings not reported before; each is one line of text.
struct NetFindings {
    std::vector<std::string> contacts;   // the game must be stopped
    std::vector<std::string> notes;      // logged only
};

// Judges successive socket snapshots against one process tree. A contact is:
//   - a TCP row the tree owns, in any state but LISTEN, whose remote is not loopback;
//   - a TIME_WAIT row (Windows gives those to pid 0) with a non-loopback remote on a local port
//     the tree held, which is how a connection that opened and closed between two scans shows;
//   - a UDP endpoint of the tree bound to one specific non-loopback address.
// A UDP endpoint bound to the wildcard address is a note: that is how the local server binds,
// and the table has no remote to tell it apart from a socket that sends out.
class NetJudge {
public:
    NetFindings judge(std::span<const SocketRow> rows, std::span<const u32> tree);

private:
    std::set<std::pair<bool, u16>> tree_tcp_ports_;   // (v6, port)
    std::set<std::string>          reported_;
};

// This process tree's contacts in one snapshot (the watcher's check, for tests and tools). A
// snapshot that cannot be read is itself reported, so a caller that stops on any line fails closed.
std::vector<std::string> non_loopback_peers(u32 pid);

// Bytes free on the volume holding `path`, or nothing if it cannot be read.
std::optional<u64> free_bytes(const std::filesystem::path& path);

// ── The game log (log_markers.cpp) ──────────────────────────────────────────────────────────────

enum class MarkerKind : u8 { Progress, Warning, Failure };

struct Marker {
    std::string_view id;         // stable; batch manifests name markers by id
    MarkerKind       kind;
    std::string_view sentence;   // what the Console shows
};

// The marker table: progress markers in the order a good launch passes them, then warnings and
// failures. "net_peer", "timeout" and "exited" are raised by the watcher, not read from a log.
std::span<const Marker> log_markers();
// Why the map loader doesn't load `map_file`, when this line of its log says so; else "".
std::string loader_refusal(std::string_view line, std::string_view map_file);
const Marker*           find_marker(std::string_view id);

// The marker a log line carries, if any. `level_hash` is rad_hash of the -level name: the engine
// logs "Finished loading level" for its own parent levels too, and only ours means "Map loaded".
const Marker* classify_log_line(std::string_view line, u64 level_hash);

// False for a game log line that may name a web address, a query, credentials, an account, a user or a
// user folder: such a line never leaves the log file (Play panel, agent reads).
bool shareable_log_line(std::string_view line);

// The script trace a game log line belongs to: "error" (a script node that could not find its actor or
// component, a script DLL that failed), "context" (the Script: / Target Actor: lines after an error),
// "load" (the loader's script lines), or empty for any other line.
std::string_view script_trace_kind(std::string_view line);

// Reads a growing log file from where it last stopped and hands back whole lines.
class LogTail {
public:
    explicit LogTail(std::filesystem::path file) : file_(std::move(file)) {}
    std::vector<std::string>     poll();   // new complete lines; a missing file gives none
    void                         skip_existing();   // what an earlier start left in the file is not handed back
    const std::filesystem::path& file() const noexcept { return file_; }

private:
    std::filesystem::path file_;
    u64                   offset_ = 0;
    std::string           partial_;
};

// The game's r14 log for `pid`: <log_dir>\[r14(client)]-[date]_[time]_<pid>.log. Without nevr only.
std::optional<std::filesystem::path> find_game_log(const std::filesystem::path& log_dir, u32 pid);

// Under nevr the game logs to <nevr root>\logs\nevr-<UTC time>.jsonl, one JSON record per line. These are
// the record's "msg" lines (a message may hold several); none for a line that is not a record.
std::vector<std::string> nevr_log_messages(std::string_view jsonl_line);
// The record's "run" id; nothing for a line that is not a record or has none.
std::optional<std::string> nevr_log_run(std::string_view jsonl_line);
// nevr's id for a game process, "<pid>-<creation FILETIME>" in lower-case hex, as its log records carry it.
std::string nevr_run_id(u32 pid, u64 created_filetime);
// <nevr root>\logs for a loader root at <nevr root>\echomaps; empty for any other loader root.
std::filesystem::path nevr_log_dir(const std::filesystem::path& loader_root);

// Follows one game process's nevr logs: every nevr-<time>.jsonl in `log_dir`, named at or after the process
// started, whose first record carries the process's run id. Each launch also opens a log for the nevr host
// a moment before the game's own; that one, older runs and other processes' logs are never read. A log nevr
// opens later in the same run (rotation) is followed too.
class NevrRunLogs {
public:
    NevrRunLogs(std::filesystem::path log_dir, u32 pid, u64 created_filetime);
    std::vector<std::string>             poll();   // the new records' msg lines, file by file
    std::optional<std::filesystem::path> newest() const;   // the latest of the run's logs found so far

private:
    std::filesystem::path log_dir_;
    u32                   pid_{};
    u64                   created_filetime_{};
    std::string           name_floor_;
    std::set<std::string> seen_;
    std::vector<LogTail>  undecided_;   // logs with no whole record yet
    std::vector<LogTail>  runs_;
};

// A log a runtime or plugin writes: "game" for the engine's lines, "loader" for the map loader's and the test start's.
struct FollowedLog {
    std::string_view source;
    LogTail          tail;
};

// One log line the watch saw, with its marker if it carries one.
struct PlayEvent {
    std::chrono::milliseconds since_launch{};
    std::string_view          source;   // "game", "loader" or "guard"
    const Marker*             marker = nullptr;
    std::string               line;
};

// Follows a running game: its r14 log, the loader log and, with NetworkGuard::On, the network: a
// guard thread scans the socket tables every 10 ms for the whole process tree, and the first
// contact, or a scan that cannot be read, kills the tree at once and yields "net_peer" events. The
// agent batch runner watches with the guard; the editor's Play without it (A17).
enum class NetworkGuard : u8 { Off, On };
class PlayWatch {
public:
    PlayWatch(GameProcess process, const std::filesystem::path& install_root, std::string_view level,
              const std::filesystem::path& maps_root, NetworkGuard guard, SocketReader read_sockets = read_socket_tables);
    // Without nevr: the game's own r14 log and `logs`. A runtime may copy the engine's lines into its own log, so a marker
    // counts only in the log that had it first.
    PlayWatch(GameProcess process, const std::filesystem::path& install_root, std::string_view level, std::vector<FollowedLog> logs);
    PlayWatch(PlayWatch&&) noexcept;
    PlayWatch& operator=(PlayWatch&&) noexcept;
    ~PlayWatch();

    std::vector<PlayEvent> poll();
    GameProcess&           process() noexcept;
    const GameProcess&     process() const noexcept;
    bool                   killed_for_network() const noexcept;
    bool                   network_guarded() const noexcept;
    // Waits for the guard's last scan, which it makes once the tree has gone; call after kill().
    void                   finish();
    std::optional<std::filesystem::path> game_log() const;

private:
    struct Guard;
    std::unique_ptr<Guard> guard_;
    std::filesystem::path  log_dir_;
    u64                        level_hash_;
    std::optional<NevrRunLogs> nevr_logs_;   // under nevr; otherwise the r14 log below
    std::optional<LogTail>     game_log_;
    std::vector<FollowedLog>   logs_;
    std::map<std::string_view, std::size_t> marker_log_;   // marker id -> the log that had it first: 0 the game's own, else logs_[n - 1]
};

}  // namespace echo::dist
