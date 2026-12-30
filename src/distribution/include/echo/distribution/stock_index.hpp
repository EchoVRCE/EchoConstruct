#pragma once

// What the stock game ships, for the format-2 exporter (D2c section 10.3, packet P3a): which keys
// are stock, whether a resource's bytes equal the stock bytes, which keys the session levels hold
// for the whole session, and each stock level's session role.

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/distribution/level_roles.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::platform {
enum class Platform : u8;   // echo/platform/platform.hpp; not every includer links platform
}

namespace echo::dist {

using Sha256 = std::array<u8, 32>;

// The (type, name) entries of a level's load list (carchiveresource); nothing when the bytes do not parse.
std::optional<std::vector<std::pair<u64, u64>>> load_list_entries(std::span<const u8> bytes);

struct StockLevelInfo {
    std::string       name;
    u64               hash{};
    levels::StockRole role{};
    levels::Scope     scope{};     // levels::replacement_scope(role)
    u64               parent{};    // 0 only for the root
};

// The replacement scope of stock level `name` from level_session_roles.tsv beside the executable (or
// in ..\registry), read once per process; nothing when the table has no row for it. For the editor's
// warnings before an export; the export itself reads the table through StockIndex.
std::optional<levels::Scope> stock_level_scope(std::string_view name);
// The role of stock level `hash` in a session (same table); nothing for a level the table lacks. Refused
// when the table cannot be read.
Result<std::optional<levels::StockRole>> stock_level_role(u64 hash);
// The sub-levels the engine loads under stock level `name` (same table, role sublevel), by name.
std::vector<std::string> stock_level_companions(std::string_view name);
// The level whose load brings in sub-level `name` when that is not its parent (a lobby section's main lobby),
// by name; nothing for every other level.
std::optional<std::string> stock_level_loader(std::string_view name);
// The name of stock level `hash` (same table); nothing for a level the table lacks.
std::optional<std::string> stock_level_name(u64 hash);

// Where level_roster.tsv and level_session_roles.tsv are read: the directory configured with
// use_registry_dir when it holds the roster, else beside the executable (the build copies both
// there), else ..\registry (the source tree's layout). Empty when none holds the roster.
std::filesystem::path registry_dir();
void                  use_registry_dir(std::filesystem::path);

// A stock script: <install>\bin\win10\scripts\<hash16>.dll and the sha256 of that file.
struct StockScript {
    u64    hash{};
    Sha256 file_sha256{};
};

// A whole aligned 4 KiB block of a stock file, as hashes only (CDN_DESIGN 5.4): its Rabin-Karp fingerprint
// (stock_block_fingerprint) and the first 8 bytes of its sha256, read little-endian. `resource` names the file:
// keys[resource], then scripts[resource - keys.size()], or kUnlistedResource for a corpus file no manifest row names.
struct StockBlock {
    u64 fingerprint{};
    u64 sha_prefix{};
    u32 resource{};
};
inline constexpr u32 kUnlistedResource = 0xFFFFFFFFu;

// A stock block found in some bytes: where it starts in them, and its StockBlock::resource.
struct BlockHit {
    std::size_t offset{};
    u32         resource{};
};

// sum of w[k] * P^(4095 - k) mod 2^64 over the 4096 bytes at `block`, P = nevrmap::kStockFingerprintPrime.
u64 stock_block_fingerprint(const u8* block) noexcept;

// What the stock game ships, as hashes only ("ECSH2"; never a byte of a game file), so the export and the
// publisher can refuse to upload stock files. Every section is sorted and unique. Files under
// nevrmap::kStockBytesMinSize are left out of resource_sha256, scripts and blocks: equal bytes that short are no
// evidence of stock.
struct StockHashes {
    Sha256                           fingerprint{};       // of the corpus and script files it was hashed from
    std::vector<Sha256>              resource_sha256;     // every corpus file
    std::vector<std::pair<u64, u64>> keys;                // every stock (type, name)
    std::vector<StockScript>         scripts;             // by hash
    // Every aligned 4 KiB block of every listed file, by (fingerprint, sha_prefix); one entry per distinct block.
    // A block equal to itself shifted by 8 bytes (so also by 1, 2 or 4: zero fill, a repeated pattern) is left out,
    // since authored files hold those too. Empty for an ECSH1 file.
    std::vector<StockBlock>          blocks;

    // A stock resource's bytes or a stock script file's bytes.
    bool contains_bytes_sha256(const Sha256&) const;
    bool contains(u64 type, u64 name) const;
    bool is_stock_script(u64 hash) const;
    // The first offset of `bytes` (any offset, not only aligned ones) where 4096 bytes equal an indexed stock block.
    // Any run of at least 8,191 bytes copied from a stock file holds a whole aligned block of it, so it is found.
    // O(bytes.size()); a sha256 is computed only where the full fingerprint matches. Safe from several threads.
    std::optional<BlockHit> find_stock_block(std::span<const u8> bytes) const;
    // The name hash of a hit's file (the key's name, or the script's hash); 0 for kUnlistedResource.
    u64 resource_name(u32 resource) const;

    // The presence bitmap find_stock_block builds from `blocks` on its first call (at most 16 MiB). A copy or an
    // assignment starts without one, so change `blocks` only before the first find_stock_block.
    class BlockFilter {
    public:
        BlockFilter();
        BlockFilter(const BlockFilter&);
        BlockFilter& operator=(const BlockFilter&);
        struct State;
        std::shared_ptr<State> state;
    };
    BlockFilter block_filter;
};

// One stock row's key in its platform's own type hash, and its size.
struct StockKeySize {
    u64 type{}, name{};
    u32 size{};
};

// The game's files where no unpacked copy of them exists: the packages of a Quest game (echo/quest/quest_stock_files.hpp).
class StockFiles {
public:
    struct Entry {
        u64         type{}, name{};
        u32         size{};
        std::size_t slot{};   // 0 = the main manifest, 1 = any other
    };
    using Visitor = std::function<void(u64 type, u64 name, std::span<const u8> bytes)>;
    virtual ~StockFiles() = default;
    virtual std::vector<Entry>      entries() const = 0;
    virtual Result<Sha256>          fingerprint() const = 0;   // changes when any answer below could
    virtual Result<std::vector<u8>> read(u64 type, u64 name, std::size_t slot) const = 0;
    // Every file once, from several threads at a time.
    virtual Status for_each(const Visitor&) const = 0;
};

// Reading an unpacked game for stock_hashes(), followed from another thread.
struct HashProgress {
    std::atomic<u64>      read{}, total{};   // bytes; both stay 0 while the hash cache still fits
    std::function<bool()> stopped;           // asked by every reader; once true the list is refused and no cache is written
};

namespace detail {
// Must-fail nogame-no-fallback: an empty install root refuses kNoInstall, as before FW 3.10.
inline bool g_mutant_no_fallback = false;
// Must-fail nogame-index-differs: the extract-only index skips the session load lists.
inline bool g_mutant_fallback_skips_session = false;
// Must-fail nogame-no-index-cache: every extract-only load walks the extract again.
inline bool g_mutant_no_index_cache = false;
// Must-fail nogame-walked-size-differs: a size from the extract walk answers same_bytes "different" unhashed.
inline bool g_mutant_walked_size_differs = false;
// Defined by the FW-NOGAME rows alone, to reach the cached extract walk.
struct ExtractCacheProbe;
// Walks of the extract by extract-only loads, so a row can count them over two exports.
inline std::atomic<unsigned> g_extract_only_walks{0};
}  // namespace detail

class StockIndex {
public:
    // Reads the stock manifests (kfclvl::kStockManifestMain, kStockManifestAux) under
    // `install_root`, the extracted corpus for sha256 comparison, and registry/level_session_roles.tsv.
    // A missing install or corpus is refused with export_codes::kNoInstall / kNoCorpus.
    static Result<StockIndex> load(const std::filesystem::path& install_root, const std::filesystem::path& corpus);
    // As above, reading level_roster.tsv and level_session_roles.tsv from `registry_dir`. The
    // two-argument form looks beside the executable, then in ..\registry (the source tree's layout).
    static Result<StockIndex> load(const std::filesystem::path& install_root, const std::filesystem::path& corpus,
                                   const std::filesystem::path& registry_dir);
    // FW 3.10: an empty `install_root` with a corpus reads the extract it sits in (its parent folder) and the same
    // session load lists and role tables, so contains, same_bytes, session_held and level answer as for the install.
    // No stock scripts are listed: stock_hashes() and script_bytes() refuse with kNoInstall, so a CDN publish or a
    // re-keyed game script still needs the game folder. extract_only() tells this index apart.
    bool extract_only() const noexcept { return extract_only_; }
    // Why an export without the game folder cannot read `corpus`: no such folder, or not the main data folder inside
    // an extract (<extract>\<main manifest>, as Help > Setup... writes it). Nothing when it can. A few file-system
    // queries, so the Problems producer asks the same question the export does.
    static std::optional<Diagnostic> extract_layout_problem(const std::filesystem::path& corpus);
    // The extract alone, keyed by the platform's own type hashes: every <manifest>/<bucket>/<file> under
    // `extract_root` for the main and aux manifest folders. Hex folder and file stems are raw hashes; other
    // stems are keyed by rad_hash. Win10 also reads level_roster.tsv (stock_parent); no session or role data.
    static Result<StockIndex> load(const std::filesystem::path& extract_root, platform::Platform);
    // Keys alone (a Quest package set's rows): contains() and row_count() answer; there are no files, so
    // shas_of_type() is empty and same_bytes() refuses. Win10 also reads level_roster.tsv, as the extract load does.
    // A repeated key keeps its first size.
    static Result<StockIndex> from_keys(platform::Platform, std::span<const StockKeySize>);

    // The same answers as an extract of these files gives, reading them where they are.
    static Result<StockIndex> from_files(std::shared_ptr<const StockFiles> files);

    bool contains(u64 type, u64 name) const noexcept;
    std::size_t row_count() const noexcept { return rows_.size(); }   // distinct (type, name) keys
    // The sha256 of every file of `type`, sorted and unique; computed once per type.
    std::span<const Sha256> shas_of_type(u64 type) const;
    // sha256 of `bytes` against the corpus file for (type, name). Cached per key.
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const;
    // sha256 of the corpus file for (type, name), the file same_bytes compares with (CDN E5: a duplicate's mark).
    Result<Sha256> sha256_of(u64 type, u64 name) const;
    // The corpus file for (type, name), the bytes sha256_of hashes (CDN E6: the source of a Duplicate asset recipe).
    Result<std::vector<u8>> bytes_of(u64 type, u64 name) const;
    // The file of stock script `hash` (the file the scripts list hashes; CDN E1: a rekey recipe's source).
    Result<std::vector<u8>> script_bytes(u64 hash) const;
    // In the load list of root, global_mp, global_tutorial, mnu_master or 0x4D82: a change to it only
    // applies when the game starts for the map (PLAY.EXPORT.SESSION_HELD).
    bool session_held(u64 type, u64 name) const noexcept;
    std::optional<StockLevelInfo> level(std::string_view name) const;
    // From level_roster.tsv: the stock parent of a roster level (0 for the root), nothing for any
    // other hash. Unlike level() it needs no session-role row, so it answers "is this a stock level".
    std::optional<u64> stock_parent(u64 level_hash) const noexcept;

    // Lists <install_root>\bin\win10\scripts\<hash16>.dll as the stock scripts. The install form of load()
    // already does; the extract form has none until this is called, which must precede the first hash query.
    void use_stock_scripts(const std::filesystem::path& install_root);
    bool is_stock_script(u64 hash) const noexcept { return scripts_.contains(hash); }
    std::vector<u64> stock_script_hashes() const;   // ascending
    // Where stock_hashes() keeps its result between runs: an ECSH2 file, reused while its fingerprint (every
    // corpus and script file's path, size and write time, and every stock key) still matches. Set it before
    // the first hash query; without it the corpus is hashed once per process.
    void use_hash_cache(std::filesystem::path ecsh2_file) { hash_cache_ = std::move(ecsh2_file); }
    // Set it before the first hash query.
    void follow_hashing(std::shared_ptr<HashProgress> progress);
    // The sha256 and the 4 KiB blocks of every corpus file and stock script, hashed once (each file streamed in
    // 4 MiB pieces, several files at a time) and shared by copies of the index. Refused when a file the manifests
    // list is missing from the corpus or cannot be read.
    const Result<StockHashes>& stock_hashes() const;
    // Whether `sha256` is the sha256 of a stock resource's (decompressed) bytes or of a stock script file.
    // When stock_hashes() is refused this answers true for everything: a check that cannot run never passes
    // game files through. Read stock_hashes() first for the reason.
    bool contains_bytes_sha256(const Sha256& sha256) const;

private:
    StockIndex() = default;

    using Key = std::pair<u64, u64>;
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept { return static_cast<std::size_t>(k.first * 0x9E3779B97F4A7C15ULL ^ k.second); }
    };
    // Per stock manifest (0 = main, 1 = aux): the row's size, or nothing when that manifest lacks the key.
    using StockSizes = std::array<std::optional<u32>, 2>;
    struct ShaCache;
    std::filesystem::path file_path(std::size_t slot, const Key&) const;
    std::string           relative_file(std::size_t slot, const Key&) const;
    Result<std::vector<u8>> read_file(std::size_t slot, const Key&) const;
    Result<StockHashes>   hash_stock_files() const;
    Result<StockHashes>   hash_packaged_files() const;
    std::optional<StockHashes> cached_hashes(const Sha256& fingerprint) const;
    StockHashes           finish_hashes(StockHashes hashes, std::vector<std::vector<StockBlock>> blocks) const;
    static Result<StockIndex> read_extract(const std::filesystem::path& extract_root);
    // read_extract once per session: walked again only when another extract is asked for or a folder of it changed.
    static Result<StockIndex> cached_extract(const std::filesystem::path& extract_root);
    static Result<StockIndex> load_extract_only(const std::filesystem::path& corpus, const std::filesystem::path& registry_dir,
                                                const std::string& first_run);
    std::vector<Diagnostic>   read_session_tables(const std::filesystem::path& corpus, const std::filesystem::path& registry_dir,
                                                  const std::string& first_run);

    std::unordered_map<Key, StockSizes, KeyHash>  rows_;
    std::shared_ptr<const StockFiles>             packaged_;   // from_files only: where every file is read
    std::unordered_set<Key, KeyHash>              session_held_;
    std::array<std::filesystem::path, 2>          corpora_;   // the extracted folder of each manifest
    // Extract-loaded only: each row's "<bucket>/<file>" per manifest, since Android buckets have no known names.
    std::unordered_map<Key, std::array<std::string, 2>, KeyHash> files_;
    std::unordered_map<u64, u64>                  roster_parents_;
    std::unordered_map<u64, StockLevelInfo>       roles_;
    std::shared_ptr<ShaCache>                     sha_cache_;
    std::unordered_map<u64, std::string>          scripts_;       // hash -> file name under scripts_dir_
    std::filesystem::path                         scripts_dir_;
    std::filesystem::path                         hash_cache_;
    bool                                          extract_only_{};
    bool                                          walked_sizes_{};   // sizes from a stat of the extract, not a game manifest

    friend struct detail::ExtractCacheProbe;
};

// Writes stock_hashes() of `stock` to `out` as an ECSH2 file, through a temporary file and a rename.
Status write_stock_hashes(const StockIndex& stock, const std::filesystem::path& out);
// Writes `hashes` as an ECSH2 file the same way (a list read back, or one a test builds).
Status write_stock_hashes(const StockHashes& hashes, const std::filesystem::path& out);
// Reads an ECSH2 file, or an ECSH1 file (no blocks); refused unless it is whole (its trailing sha256 matches),
// every section is sorted and every block names a listed file.
Result<StockHashes> read_stock_hashes(const std::filesystem::path& file);

}  // namespace echo::dist
