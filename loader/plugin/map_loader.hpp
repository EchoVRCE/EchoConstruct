#pragma once

// The loader's core, free of hooks so the host test drives exactly what the DLL runs.
//
// start() runs once at the host's init, before any engine file I/O, and does file I/O only: it reads
// every .kfclvl's central directory and manifest.json (from <root>\maps\ or, on a test launch, only
// from maps\.testmap\), keeps one map per level (the pick), freezes the ADD arbitration, builds each
// map's immutable redirect rows and the LevelSession that decides which maps are live. Notices are
// only queued there; they are shown later, from a hook or a thread of their own.
// Everything else runs on engine threads from the hooks: on_level_load() extracts and verifies every
// member of the adds packages before saying which to hand to AddManifestPackage, on_mount_result()
// tells the session which merged, and path redirects serve the cached members.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "arbitration.hpp"
#include "level_session.hpp"
#include "log_sink.hpp"
#include "map_programs.hpp"
#include "redirect_index.hpp"
#include "script_gate.hpp"

namespace echo::maploader {

// r14_glb_global_root: loaded once per process, before any play level's resources.
inline constexpr std::uint64_t kGlobalRootLevel = 0x43934C379CF1E366ull;

// The engine converts paths into 0x200-wide-character buffers.
inline constexpr std::size_t kEnginePathChars = 0x200;

struct LoaderOptions {
    std::wstring root;           // <root>\cache; the log sits beside it
    std::wstring command_line;   // GetCommandLineW()
    std::wstring stock_scripts;  // <exe dir>\scripts
    std::wstring maps_dir;       // maps_folder(): where the installed .kfclvl files are
    bool         testmap = false;   // the editor's test launch: index only maps_dir\.testmap
    std::function<bool(std::uint64_t level)> allow = {};   // LoaderHost::allow
    std::span<const kfclvl::GameScript>      game_scripts = kfclvl::kGameScripts;   // the tests bring their own
    std::span<const ReviewedDll>             reviewed_dlls = kReviewedDlls;         // the tests bring their own
};

// What the game's request for a script gets: what it asked for, as without us; the file in `out`; or nothing at all.
enum class ScriptAnswer { NotOurs, Load, Refused };

// The maps folder: <root>\maps (LROOT\maps under nevr; %ECHOMAPS_ROOT%\maps for the launch-batch runner and
// the tests). Empty when root is.
std::wstring maps_folder(const std::wstring& root);

// Receives one in-game notice line (ui_notice's queue_notice in the DLL). Cold; may be called from
// start() under the loader lock, so it must only append.
using NoticeSink = std::function<void(std::wstring line)>;

struct MountStep {
    std::uint64_t package{};
    std::size_t   map{};
};

enum class PathKind { Manifest, Package, Script };

class MapLoader {
public:
    void start(const LoaderOptions& options, LogSink log, NoticeSink notice = {});

    bool has_maps() const noexcept { return !maps_.empty(); }
    // A map that can be loaded, or a refused one whose level some server may still ask for.
    bool needs_hooks() const noexcept { return has_maps() || !refused_levels_.empty(); }
    // Why the map that brings this level can't be played. Empty for every level the game has itself, which loads instead.
    std::optional<std::string> refusal_of(std::uint64_t level_hash) const;
    // Pick winners only, sorted by file name (kfclvl::format2::pick_precedes).
    const std::vector<InstalledMap>& maps() const noexcept { return maps_; }
    const Arbitration& arbitration() const noexcept { return arbitration_; }
    // Null until start() has indexed at least one map.
    LevelSession* session() noexcept { return session_.get(); }
    // Before the first level load, when the level-scoped hooks can't be armed: nothing follows the live map then, so
    // a map that needs that to share a name doesn't mount.
    void without_level_hooks() noexcept { level_hooks_ = false; }
    std::atomic<const LiveTable*>& live() noexcept { return live_; }
    // The map's immutable rows, or null for a map with no override rows, swaps or override scripts.
    MapRedirects* redirects(std::size_t map) const noexcept { return redirects_[map].get(); }

    // For FileExists / FileOpen. Returns true and writes the cache path (UTF-8) when `path` names a
    // package file or script this process serves. An override script is served only while its map is
    // live; this never takes the session lock (these hooks may run under the engine's R+80).
    bool redirect(const char* path, char* out, std::size_t out_cap, PathKind* kind = nullptr);
    // For the script LoadLibrary funnel, the only place the game loads a script through. A script of a map comes
    // from the gate. The game's own scripts are not ours, with or without a map. A script DLL from anywhere else is
    // refused, whoever brought it.
    // A served override script is reported to the session (its residency is checked at the next PLAY fire).
    ScriptAnswer script_to_load(const char* path, char* out, std::size_t out_cap);

    // Called on every CncaGameSpace::Load fire, before the original runs. A map's adds mount once, at
    // the first load of its own level; the map -level names and replacements of process-scoped levels
    // mount at r14_glb_global_root already, because they are live from the start. Any other merge point
    // is unsafe (an ungated merge during the offline lobby once hard-AV'd in cpackagemanifest), and a
    // merged package stays for the whole process, so mounting another level's map would change that
    // level too. `engine_ready` is false while the resource manager singleton is still null.
    // A replacement of a stock level also needs the host's yes (LoaderOptions::allow), asked before it mounts
    // and again at each load of its level; after a no the stock level loads.
    std::vector<MountStep> on_level_load(std::uint64_t level_hash, bool engine_ready);
    // AddManifestPackage's result for a step on_level_load returned (0 = merged).
    void on_mount_result(const MountStep& step, std::int64_t rc);

    // From a map's own level load until a level that isn't part of it loads, and while a map changes a level of the
    // game. Lock-free.
    bool map_level_loaded() const noexcept { return level_map_ != kNoMap || live_ != nullptr; }

private:
    struct MapFile {
        std::wstring  path;
        std::uint64_t size{};
        std::uint64_t mtime{};
        std::string   sha256;   // of the whole .kfclvl, computed on first extraction
        std::wstring  cache_folder;   // the whole path; empty until claimed

        std::string stamp() const { return std::to_string(size) + " " + std::to_string(mtime); }
    };
    struct CacheRecord {
        std::wstring folder;               // in <root>\cache
        std::string  stamp, sha256, map;   // of the map file it was unpacked from
    };
    struct Served {
        std::size_t map;
        bool        override_script;
    };

    void ensure_maps_folder() const;
    void index_maps(const std::wstring& dir);
    std::wstring               cache_root() const;
    std::optional<CacheRecord> read_cache_record(const std::wstring& folder) const;
    void                       read_cache(bool prune);
    void                       adopt_older_cache(const std::wstring& name);
    bool                       claim_cache_folder(std::size_t map, std::string& why);
    void drop_shadowed_maps();
    void build_session(std::string_view level_arg);
    std::optional<std::size_t> find_map_by_level(std::uint64_t level_hash) const;
    bool        leaves_map(std::uint64_t level_hash) const;
    bool        mounts_at(std::size_t map, std::uint64_t level_hash) const;
    const ScriptInfo* script_row(std::size_t map, std::uint64_t asset) const;
    // The map that answers for a script now, if any: the map that adds it, else a live one's override. A map that
    // only counts on the game's own file doesn't answer for it.
    std::optional<Served> script_owner(std::uint64_t asset) const;
    // The file to load for a script of a map, "" when refused. For a program that is this DLL.
    std::string script_file(std::size_t map, std::uint64_t asset);
    // Each says in `why` what is wrong when it gives nothing. Called with cache_mutex_ held.
    std::optional<std::wstring> game_script_file(std::size_t map, const ScriptInfo&, std::string& why);
    std::optional<std::wstring> program_file(std::size_t map, const ScriptInfo&, std::string& why);
    ScriptAnswer other_script(const char* path);
    // `why_not`: why the answer is "", when it is.
    std::string cached_member(std::size_t map, const std::string& member, std::string* why_not = nullptr);
    void        refuse_level(std::uint64_t level_hash, const std::string& why);   // the first reason stays
    // Puts the package manifest with the map's own names beside the unpacked one at `path`, and `path` on it.
    bool        own_names_manifest(std::size_t map, const MemberInfo& manifest, std::wstring& path, std::string& why);
    bool        host_allows(std::size_t map);
    bool        verify_adds(std::size_t map);
    bool        ensure_file_sha(std::size_t map);
    void        adds_failed(std::size_t map);
    void        say(const std::string& line) const;
    void        notify(std::wstring line) const;

    LoaderOptions             options_;
    LogSink                   log_;
    NoticeSink                notice_;
    std::vector<InstalledMap> maps_;
    std::vector<MapFile>      files_;
    std::vector<CacheRecord>  cache_records_;   // as found by start()
    ScriptGate                gate_;
    MapPrograms               programs_;
    Arbitration               arbitration_;

    std::vector<std::unique_ptr<MapRedirects>> redirects_;
    std::atomic<const LiveTable*>              live_{nullptr};
    std::unique_ptr<LevelSession>              session_;

    std::mutex                                   cache_mutex_;
    std::unordered_map<std::string, std::string> cached_;   // "<map>|<member>" -> path, "" = refused
    std::vector<bool>                            refused_maps_; // failed mount verification: serve nothing
    mutable std::mutex                           refused_levels_mutex_;
    std::unordered_map<std::uint64_t, std::string> refused_levels_;   // levels only a refused map has -> why, for the player
    bool                                         level_hooks_ = true;

    static constexpr std::size_t kNoMap = static_cast<std::size_t>(-1);
    std::atomic<std::size_t>     level_map_{kNoMap};   // the map whose level loaded last

    std::vector<bool> mounts_at_root_;   // fixed by build_session

    std::mutex        level_mutex_;
    long              fires_ = 0;
    std::vector<bool> mount_tried_;
};

}  // namespace echo::maploader
