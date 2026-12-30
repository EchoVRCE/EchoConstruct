#pragma once
// EVR-Runtime (github.com/echo-vrce/EVR-Runtime) in a game folder: what is there, the signed release, install, undo and
// remove, and a private test copy of the game to play maps in. No interface text: pages turn a Reason into words.
// The editor never updates an installed runtime; the game's own UPDATES menu does.
//
// `bin` is always the folder holding echovr.exe (bin\win10). Everything here blocks: use a worker thread.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::evr {

enum class Reason {
    None,
    // Network
    Offline, Cancelled, HttpStatus, ForeignHost, TooLarge, CutOff,
    // The signed release
    Malformed, NotReleaseKey, BadSignature, UnsupportedFormat, WrongChannel, Expired, NoPcFiles, NeedsOtherLoader, UnsafePath,
    WrongSize, WrongHash, FileMissing,
    // The game folder
    NotAGameFolder, GameRunning, NotWritable, LinkedFolder, NevrPresent, ForeignHidDll, OlderThanInstalled, FailedToStartBefore,
    NoSpace, BackupFailed, WriteFailed, NotInstalled, NothingToUndo, ChangedSince,
    // The test copy
    BadMapLoader, NotOurFolder, LinkFailed,
    // The test start (test_start.hpp)
    RuntimeDamaged, OwnBuildNotAccepted, NameTaken, OtherPlugins, BadConfig,
};

struct Problem {
    Reason      reason = Reason::None;
    std::string subject;   // the file, address or version it is about
    std::string detail;    // for "Copy details", not for a label
    bool ok() const { return reason == Reason::None; }
};

// ── What is installed ───────────────────────────────────────────────────────────────────────────

enum class State {
    None,         // neither runtime
    Ready,        // EVR-Runtime, complete
    Damaged,      // EVR-Runtime, see `fault`
    OwnBuild,     // EVR-Runtime without a signed manifest, and the user hasn't said yes to this build
    OldRuntime,   // nEVR only
    Both,         // nEVR and EVR-Runtime
    ForeignHid,   // a hid.dll that is not EVR-Runtime's
};
enum class Fault {
    None,
    LoaderMissing,     // a version is installed, but hid.dll is gone
    NoActiveVersion,   // hid.dll is there, but state.json is missing, unreadable or names no version
    FilesMissing,
    FilesChanged,
    Unsigned,          // the manifest is not signed by the release key, or is for another version
};

struct Installed {
    State state = State::None;
    Fault fault = Fault::None;
    std::vector<std::string> fault_files;   // for FilesMissing and FilesChanged, relative to release_dir

    std::string version;            // the active one, "1.0.1"
    std::string pending;            // downloaded by the game's UPDATES menu, active at its next start
    std::string channel;            // "stable" or "beta", when the version is signed
    std::string own_build;          // without a manifest: the hash that stands for exactly these programs
    unsigned    failed_starts = 0;
    std::vector<std::string> failed_versions;   // the runtime went back from these and never offers them again
    bool        loader_known = false;           // hid.dll is byte for byte the one this editor installs

    std::filesystem::path bin, release_dir, maps_dir, log;   // log: evr-runtime.log
};

// Reads only. By default it compares file sizes; `hash_files` reads every file of the version (about 30 MB).
struct Seams;
Installed inspect(const std::filesystem::path& bin, bool hash_files = false);
Installed inspect(const std::filesystem::path& bin, bool hash_files, const Seams&);

// The Installed::own_build the user said yes to; it counts as Ready. The app keeps it in the user's settings.
void        accept_own_build(std::string own_build);
std::string accepted_own_build();

// ── The release ─────────────────────────────────────────────────────────────────────────────────

struct ReleaseFile { std::string path, url, sha256; std::uint64_t size = 0; };
struct Release {
    std::string              version, channel, commit, title;
    std::vector<std::string> notes;
    std::uint64_t            expires = 0;   // Unix seconds
    std::vector<ReleaseFile> files;         // of plugins\versions\<version>
    std::uint64_t            total_bytes = 0;
    std::string              envelope;      // the signed document; run_install checks this again, not the fields above
};
struct ReleaseCheck { Problem problem; std::optional<Release> release; };

struct Progress { std::atomic<std::uint64_t> done{}, total{}; std::atomic<bool> cancel{}; };

// Signature by the RELEASE key, stable channel, not expired, right loader, safe paths and addresses, sizes within limits.
ReleaseCheck verify_release(std::string_view envelope, const Seams&);
// The latest stable release from GitHub, verified. The manifest only, about 10 KB.
ReleaseCheck fetch_release(const Seams&, Progress&);
// A version folder on disk: signature, and the size and hash of every file. An installed version does not expire.
ReleaseCheck verify_release_folder(const std::filesystem::path& dir, const Seams&);

// ── Installing ──────────────────────────────────────────────────────────────────────────────────

struct PlannedFile { std::filesystem::path path; std::uint64_t size = 0; bool replaces = false; };
struct InstallPlan {
    Problem                  refusal;          // not ok: run_install would refuse for this reason
    std::vector<PlannedFile> files;            // everything that would be written in the game folder; empty: nothing to do
    std::uint64_t            download_bytes = 0;
    std::filesystem::path    downloads, backups;
};
struct ChangeResult {
    Problem                  problem;
    Problem                  put_back;   // set when a failed change could not be undone completely
    std::filesystem::path    journal;    // empty when nothing was changed
    std::vector<std::string> kept;       // files an undo left because something else changed them since
};

InstallPlan plan_install(const std::filesystem::path& bin, const Release&, const Seams&);
// Downloads, checks, then writes; hid.dll comes last and switches it on. A failure puts the folder back.
ChangeResult run_install(const std::filesystem::path& bin, const Release&, const Seams&, Progress&);
// Undoes the newest install or remove of this folder. Maps, config.json, cdn\ and versions the runtime fetched stay.
ChangeResult undo_last(const std::filesystem::path& bin, const Seams&);
// Takes out hid.dll, all versions and the runtime's own state, whoever installed them. The same things stay as in undo_last.
ChangeResult remove_runtime(const std::filesystem::path& bin, const Seams&);
// A change was cut short by a crash or power cut. undo_last puts the folder back; install and remove do that first.
bool was_interrupted(const std::filesystem::path& bin, const Seams&);

// ── The test copy ───────────────────────────────────────────────────────────────────────────────

struct TestCopy {
    Problem                  problem;
    std::uint64_t            needed_bytes = 0;   // with NoSpace
    std::filesystem::path    root, bin, game_exe, maps_dir, runtime_log;
    std::vector<std::string> left_out;           // files and folders of the game's bin\win10 that are not in the copy
};
// Copies the game's program files, the runtime and our map loader into <playtest>\<hash of the game folder>. The runtime
// is the game's own when that is complete, else a checked release in our download folder: the first time that asks GitHub
// (about 45 MB, `progress` counts it before the copying), later calls need no network. Refused only when nEVR is there.
// The game's _data is linked, never copied. Later calls copy only what changed; maps already in the copy stay.
TestCopy prepare_test_copy(const std::filesystem::path& game_bin, const std::filesystem::path& our_map_loader, const Seams&, Progress&);
// The only way to delete a test copy: links are removed as links. Refuses anything that is not one of ours.
Problem remove_test_copy(const std::filesystem::path& root, const Seams&);

// ── Seams ───────────────────────────────────────────────────────────────────────────────────────

struct HttpReply {
    Problem                      problem;
    int                          status = 0;
    std::string                  location;    // of a redirect
    std::optional<std::uint64_t> announced;   // Content-Length
    std::vector<std::uint8_t>    body;
};
// hid.dll is not in their signed manifest, so the editor carries the hash of the one it installs.
struct PinnedLoader { std::string url, sha256; std::uint64_t size = 0; unsigned abi = 0; };

std::array<std::uint8_t, 32> release_key();
const PinnedLoader&          pinned_loader();
std::filesystem::path        default_work_dir();       // <app data>\evr: downloads and backups
std::filesystem::path        default_playtest_dir();   // <app data>\playtest

struct Seams {   // Seams{} is the real thing; tests replace parts of it
    std::function<HttpReply(std::string_view url, std::uint64_t max_bytes, Progress&)> fetch;   // one request, no redirects
    std::function<bool()>                                      game_running;
    std::function<std::uint64_t(const std::filesystem::path&)> free_bytes;
    std::function<void()>                                      before_write;   // before each change to a game folder
    std::function<std::string()>                               accepted_build = accepted_own_build;
    std::array<std::uint8_t, 32>                               key = release_key();
    PinnedLoader                                               loader = pinned_loader();
    std::chrono::system_clock::time_point                      now = std::chrono::system_clock::now();
    std::filesystem::path                                      work_dir = default_work_dir();
    std::filesystem::path                                      playtest_dir = default_playtest_dir();
};

}  // namespace echo::evr
