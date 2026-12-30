#pragma once

// Which installed maps are live, fire by fire (D2c section 7-section 8). h_LevelLoad calls, in this order:
// on_fire (before o_LevelLoad; may say block), o_LevelLoad, on_fire_done. h_GsUnload calls on_unload
// after the original unload returned 0. Every change of the live combination is published to `live`
// (seq_cst store of an immutable, never-freed LiveTable, or null for none).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/distribution/level_roles.hpp>

#include "arbitration.hpp"
#include "log_sink.hpp"
#include "origin_log.hpp"
#include "redirect_index.hpp"

namespace echo::maploader {

using levels::Scope;
using levels::StockRole;

// One row of the generated stock_levels.hpp (P1b, from registry/level_session_roles.tsv and
// registry/level_json_reads.tsv).
struct StockLevel {
    std::uint64_t                  hash;
    std::string_view               name;
    StockRole                      role;
    Scope                          scope;        // levels::replacement_scope(role)
    std::uint64_t                  parent;       // 0 only for the root
    std::span<const std::uint64_t> json_reads;   // JsonConfig keys this level reads (N1)
};

enum class FireClass : std::uint8_t { PlayMap, PlayStock, Session, Inherit };
enum class Residency : std::uint8_t { Released, Resident, Unknown };

struct Fire {
    std::uint64_t level;
    Origin        origin;   // OriginLog::take(level)
    const void*   gs;       // FE050's `space`; the same pointer h_GsUnload receives (P0b F14b)
};

// The engine's answers, behind an interface so host tests can fake them. P2a's EngineProbe reads
// FA3410, the resource manager's rows, the JsonConfig registry and GetModuleHandleW. Every call
// happens on the engine thread inside h_LevelLoad, where R+80 is not held (P0b L2).
class ResidencyProbe {
public:
    virtual ~ResidencyProbe() = default;

    // AcquireSRWLockShared + Release on R+80: returns once every exclusive holder that could have
    // read the previous table has finished its lookup, served-bit store and resident insert.
    virtual void barrier() = 0;

    // The resident map only (FA3410, plus one linear scan when the table is dirty). The JsonConfig
    // registry is NOT consulted here: a registry entry can outlive its level, so it
    // has its own question below.
    virtual Residency resource(const OverrideRow& row) = 0;

    // The registry entry for `key` (the engine's lookup through the original or its trampoline), or null.
    // The session compares the entry at fire start with the entry at on_fire_done: only a key that
    // was absent before and present after was registered from this load's served bytes.
    virtual const void* json_entry(std::uint64_t key) = 0;

    virtual Residency module(const std::wstring& cache_path) = 0;

    // A served script that is a program (loader/script-host): Resident while a record of the game holds it.
    virtual Residency program(std::uint64_t script) = 0;
};

struct BlockInfo {
    enum class Kind : std::uint8_t { Conflict, Unknown, Refused } kind;   // Refused: only `level` and `refusal` are set
    std::uint64_t level;          // the incoming level
    std::string   level_label;    // its roster or map name, else hex
    std::string   played;         // the map whose resident rows cause the block
    bool          target_is_map;  // the incoming level is an installed map (text: "to play '<B>'")
    std::size_t   resident;       // conflicting (or unknown) rows
    std::vector<std::pair<std::uint64_t, std::uint64_t>> sample = {};   // first 5 (type, name)
    std::string   refusal = {};   // why the map that has this level can't be played, for the player
};
struct Verdict {
    bool      block = false;
    BlockInfo info;
};

class LevelSession {
public:
    // `redirects` is indexed like `maps` (null for a map with no rows and no swaps). `prearm` is the
    // installed Play-scoped map named by -level, if any. `maps` holds only pick winners (section 4.2).
    LevelSession(const std::vector<InstalledMap>& maps, std::vector<MapRedirects*> redirects,
                 std::span<const StockLevel> stock, std::optional<std::size_t> prearm,
                 std::atomic<const LiveTable*>& live, LogSink log);

    // section 7.2 for the play map. A map's chain is its level, its parent_hash and the roster parents up to
    // the root, plus its clone_source_hash (the payload's second load of the cloned level
    // inherits).
    FireClass classify(const Fire& fire) const noexcept;

    // From MapLoader::on_mount_result: whether the map's adds package merged. A map whose adds did not
    // merge is never published.
    void on_adds_merged(std::size_t map, bool merged);

    // The host's answer for a replacement whose level is about to load. While withheld the map counts as not
    // installed: its level loads, and is judged, as the stock one.
    void set_withheld(std::size_t map, bool withheld);

    // Before o_LevelLoad. First drops any binding `fire.gs` still has from an earlier load (FE050
    // unloads a reused gamespace while it is marked in progress, so on_unload cannot; P0b F14c), then
    // marks it in progress, then step 0 (any replacement of this level, any scope but Process, binds
    // to this gs: Load scope, and Play-scoped replacements by R7), then the class's action. A PLAY
    // fire runs the sweep: publish without the withdrawn maps, barrier, probe served rows, and
    // block on a conflicting or unknown resident row (section 8.3-section 8.4). Samples json_entry for the served
    // JsonConfig keys so on_fire_done can tell which ones this load registered.
    Verdict on_fire(const Fire& fire, ResidencyProbe& probe);

    // After o_LevelLoad returned. Records which served JsonConfig keys this load newly registered
    // (N1: only those can conflict later, and only for a chain that reads them), then clears the
    // in-progress mark.
    void on_fire_done(const void* gs, ResidencyProbe& probe);

    // After the original unload returned 0 (P0b F14c: a failed unload keeps its level loaded). Ignored
    // while `gs` is in progress. Withdraws what `gs` was bound to and republishes. Returns the level
    // last fired on `gs` (0 if none) so the hook can OriginLog::drop it (N3).
    std::uint64_t on_unload(const void* gs) noexcept;

    // `cache_path` is empty for a program, which has no file.
    void note_script_served(std::size_t map, std::uint64_t asset, const std::wstring& cache_path);
    std::optional<std::size_t> play_map() const noexcept;
    // Lock-free, for path hooks that may run while the engine holds R+80 (never take the session
    // lock there): 0 when `map` is not in the published live set, else its 1-based precedence.
    std::uint32_t live_rank(std::size_t map) const noexcept;

    // A cold path failed: live = null and latch the taint (any served row of a non-Process map, the
    // play map's level and chain). Cannot throw.
    void disable() noexcept;
    // While disabled and tainted, the only check h_LevelLoad runs (section 8.5); constexpr and latched data.
    std::optional<BlockInfo> disabled_fire_check(std::uint64_t level) const noexcept;

private:
    using RowRef = std::pair<std::size_t, std::uint32_t>;   // (map, row)

    struct Map {
        std::uint64_t                level = 0;
        std::string                  name;
        Scope                        scope = Scope::Play;
        bool                         replacement = false;
        bool                         merged = false;
        bool                         withheld = false;
        MapRedirects*                redirects = nullptr;
        std::vector<std::uint64_t>   inherits;    // ancestors and clone source: classify step 2
        std::vector<std::uint64_t>   chain;       // section 8.4 chain: level, inherits, roster descendants
        std::vector<std::uint32_t>   by_key;      // row indices sorted by (type, name)
        std::vector<std::uint32_t>   json_rows;   // rows of CJsonResource type: registry keys
        std::vector<std::uint8_t>    logged;      // per row, session thread only: 1 served line out, 2 late_key line out
        std::vector<std::pair<std::uint64_t, std::wstring>> scripts;   // served, not yet seen released
    };
    void log_keyed(Map& map, std::uint32_t row, std::uint8_t bit, bool served) const;
    struct Binding {
        const void*                  gs = nullptr;
        std::uint64_t                level = 0;
        std::uint64_t                pending_drop = 0;   // the previous level of a reused gs (N3)
        std::optional<std::size_t>   load;               // the replacement step 0 bound here
        bool                         in_progress = false;
        std::vector<RowRef>          json_absent;        // registry keys absent at fire start
    };

    const StockLevel*          stock(std::uint64_t level) const noexcept;
    std::optional<std::size_t> installed(std::uint64_t level) const noexcept;
    std::optional<std::size_t> playable(std::uint64_t level) const noexcept;   // installed and not withheld
    std::vector<std::uint64_t> ancestors(std::uint64_t parent) const;
    std::vector<std::uint64_t> fire_chain(std::uint64_t level, std::optional<std::size_t> map) const;
    std::optional<std::uint32_t> find_row(std::size_t map, std::uint64_t type, std::uint64_t name) const noexcept;
    const std::array<std::uint8_t, 32>* expected_sha(std::uint64_t type, std::uint64_t name,
                                                     std::optional<std::size_t> x,
                                                     const std::vector<std::uint64_t>& chain) const;
    std::string label(std::uint64_t level) const;
    FireClass   classify_locked(const Fire& fire) const noexcept;
    Binding&    binding(const void* gs);
    std::vector<std::size_t> combo() const;
    void        publish();
    Verdict     on_play(std::optional<std::size_t> x, const Fire& fire, ResidencyProbe& probe);
    void        sample_json(Binding& b, ResidencyProbe& probe);
    void        unload_locked(const void* gs, std::uint64_t& level);
    void        log(const std::string& line) const;

    std::vector<Map>                  maps_;
    std::vector<const StockLevel*>    stock_;          // sorted by hash
    std::vector<std::pair<std::uint64_t, std::size_t>> installed_;   // (level, map) sorted by level
    std::span<const StockLevel>       stock_rows_;
    std::atomic<const LiveTable*>&    live_;
    LogSink                           log_;
    mutable SRWLOCK                   lock_ = SRWLOCK_INIT;

    std::optional<std::size_t>        prearm_;
    bool                              prearm_open_ = false;
    std::optional<std::size_t>        play_;
    const void*                       play_gs_ = nullptr;
    std::vector<Binding>              bindings_;
    std::set<RowRef>                  json_held_;       // served keys this process's registry took (N1)
    std::map<std::vector<std::size_t>, std::unique_ptr<LiveTable>> cache_;   // never erased (section 6.2)
    std::vector<std::size_t>          published_;
    std::unique_ptr<std::atomic<std::uint32_t>[]> live_rank_;   // per map, mirrors published_

    bool                              disabled_ = false;
    bool                              tainted_ = false;
    std::uint64_t                     taint_level_ = 0;
    std::optional<std::size_t>        taint_map_;
    std::array<std::uint64_t, 16>     taint_chain_{};
    std::size_t                       taint_chain_len_ = 0;
};

}  // namespace echo::maploader
