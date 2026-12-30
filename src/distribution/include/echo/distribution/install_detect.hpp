#pragma once

// First-run support: which Echo VR build is installed, what its packaged data holds, and the corpus
// cache the editor reads game data from. A community user has only the game install, so the corpus
// (one file per manifest row, grouped by type) is built from it once, under
// <app data>\corpus\<echovr.exe md5>\. Nothing here ever writes into the install.

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::dist {

// ── The installed build ─────────────────────────────────────────────────────────────────────────

struct GameBuild {
    std::string exe_md5;   // lowercase hex; empty when echovr.exe could not be read
    bool        known{};   // the build the editor and the map loader were made for (kEchoVrMd5)
};
GameBuild identify_game_build(const std::filesystem::path& install_root);

// ── The packaged data ───────────────────────────────────────────────────────────────────────────

// The primary manifest as the game shipped it. The editor's references were measured on this data
// set; a different row count means the install's data was modified (R11).
inline constexpr std::string_view kStockManifestName = "48037dc70b0ecab2";
inline constexpr std::size_t      kStockResourceCount = 69712;

struct DataManifest {
    std::string           name;   // the manifest's file name; also the corpus folder it extracts to
    std::filesystem::path file;
    std::string           file_md5;
    u64                   file_size{};
    Manifest              manifest;
    std::vector<u64>      part_sizes;        // packages/<name>_<i>, i < package_count
    std::vector<i64>      part_write_times;  // with the sizes and the manifest's md5, what a cache was built from
    u64                   extracted_bytes{};   // sum of resource sizes: the corpus folder's size
};

struct GameData {
    std::filesystem::path     dir;         // <install>\_data\<id>\rad15\win10
    std::vector<DataManifest> manifests;   // largest first: [0] is the corpus the editor opens
    u64                       extracted_bytes() const;
    u64                       package_bytes() const;
    std::size_t               resource_count() const;
};

// Manifest file = a 24-byte header {"ZSTD"|"NONE", u32, u64 payload size, u64 stored size} + the payload.
Result<Manifest> read_manifest_file(const std::filesystem::path& file);
// The same, from the file's bytes; `subject` names it in a refusal.
Result<Manifest> read_manifest_bytes(std::span<const u8> bytes, const std::filesystem::path& subject);

// Reads every manifest under the install's rad15\win10 data folder and checks that each row lies
// inside a frame and each frame inside its package part. Read-only.
Result<GameData> read_game_data(const std::filesystem::path& install_root);

// The bucket folder a type's files go in: its type name when known, else 0x<HASH>, as the reference corpus names them.
std::string corpus_bucket_name(u64 type_hash);
// A resource's file name: <name>.bin for the names the reference corpus uses, else 0x<HASH>.bin.
std::string corpus_file_name(u64 resource_hash);
// One corpus file's bytes by type hash and resource hash; false when it is absent or unreadable.
bool read_corpus_file(const std::filesystem::path& corpus, u64 type_hash, u64 resource_hash, std::vector<u8>& out);

// ── The corpus cache ────────────────────────────────────────────────────────────────────────────

Result<std::filesystem::path> editor_data_root();   // <app data> (echo/foundation/app_data.hpp)
// The folder the editor makes inside a folder the user picks for extracted game data. Everything it
// extracts goes in there, never beside it, so the user's own files in the picked folder are never touched.
inline constexpr const wchar_t* kExtractFolderName = L"EchoConstruct Extract";
// The stock build's extracted game data, measured: 15.3 GB in about 70,000 files.
inline constexpr u64 kTypicalExtractBytes = 15'300'000'000ull;

// The folder corpus caches go in: the extract folder the user chose, else <app data>\corpus.
std::filesystem::path corpus_cache_root(const std::filesystem::path& editor_root, const std::filesystem::path& extract_root);
// The same, refused (SETUP.CACHE_ROOT_FOREIGN) when the chosen extract folder carries no owner marker, and
// (SETUP.NO_LOCALAPPDATA) when there is no app data folder for the default.
Result<std::filesystem::path> usable_cache_root(const std::filesystem::path& extract_root);
// The extract folder for a folder the user picked: <picked>\EchoConstruct Extract, or `picked` itself when
// it already is one the editor made. Refuses (SETUP.EXTRACT_PLACE) a drive root, the game install or a
// folder inside it, the editor's own folder or a folder inside it, and a folder inside one the editor
// manages. Creates nothing; the caller makes it with make_owned_dir.
Result<std::filesystem::path> extract_root_for(const std::filesystem::path& picked, const std::filesystem::path& install_root,
                                               const std::filesystem::path& editor_dir);

// <cache root>\<echovr.exe md5>
std::filesystem::path corpus_cache_dir(const std::filesystem::path& cache_root, std::string_view exe_md5);
// The folder the editor opens as its corpus: <cache>\<primary manifest name>.
std::filesystem::path corpus_path(const std::filesystem::path& cache_dir, const GameData&);

enum class CacheState : u8 { Missing, Partial, Complete, Stale };
// Stale: the cache was built from different game data than the install holds now, or a file it
// recorded as written is gone or has a different size.
CacheState corpus_cache_state(const GameData&, const std::filesystem::path& cache_dir);

// Whether `corpus` (the folder the editor opens) can be opened. A folder in a cache the editor made
// (under `cache_root`, or in a folder carrying the owner marker) counts only once its extraction
// finished and every file it wrote is still there at its size (SETUP.CACHE_UNFINISHED otherwise); any
// other folder, such as a developer's --corpus, only has to exist.
Status check_corpus_ready(const std::filesystem::path& corpus, const std::filesystem::path& cache_root);

// True when `inner` is `outer` or lies inside it, after resolving junctions, links and "..". A path
// that cannot be resolved counts as inside, so a refusal built on this fails closed.
bool may_lie_within(const std::filesystem::path& outer, const std::filesystem::path& inner);

// True when `path` lies in %LOCALAPPDATA%\EchoEditor while <app data> is EchoConstruct. After the app data
// move the copied settings still read the corpus there, so nothing may move, clear or write into that folder.
bool in_left_behind_app_data(const std::filesystem::path& path);

// Bytes the extraction still has to write into `cache_dir`, counting what an interrupted run finished.
u64 bytes_still_needed(const GameData&, const std::filesystem::path& cache_dir);
// Refuses when `free` cannot hold `needed` plus a margin; an unknown `free` passes.
Status check_disk_space(u64 needed, std::optional<u64> free);

struct ExtractProgress {
    std::atomic<u64> bytes_done{};
    std::atomic<u64> bytes_total{};
    std::atomic<u32> frames_done{};
    std::atomic<u32> frames_total{};
};

struct ExtractOptions {
    unsigned              workers{};    // 0: one per core, at most 8
    std::function<void()> after_frame;  // called by the worker after each finished frame
    std::filesystem::path extract_root; // the extract folder the user chose; empty: <app data>\corpus
};

enum class ExtractOutcome : u8 { Complete, Cancelled, Failed };
struct ExtractResult {
    ExtractOutcome outcome{ExtractOutcome::Failed};
    Status         status;
};

struct MoveResult {
    ExtractOutcome        outcome{ExtractOutcome::Failed};
    Status                status;
    std::filesystem::path cache_dir;      // where the cache is now
    bool                  old_removed{};  // false: the old copy is still there (status says why)
};
// Moves a finished cache the editor made into the cache root for `extract_root`, keeping its folder
// name. A rename where the drive allows it; else a copy that is checked before the old copy is removed.
// A cancelled or failed copy removes only the folder it made.
MoveResult move_corpus_cache(const std::filesystem::path& from_cache, const std::filesystem::path& extract_root, ExtractProgress&,
                             const std::atomic<bool>& cancel);

// Writes <cache>\<manifest>\<bucket>\0x<RESOURCE>.bin for every row. Resumable: finished frames are
// journaled, and a later call skips them. A stale cache the editor made is cleared first. Refuses a cache
// inside the install, one outside the cache root (usable_cache_root of `options.extract_root`), a
// foreign folder, too little free disk, and a cache another process is extracting into (it holds
// <cache>.lock). `cancel` is honoured between frames.
ExtractResult extract_corpus(const GameData&, const std::filesystem::path& install_root,
                             const std::filesystem::path& cache_dir, ExtractProgress&,
                             const std::atomic<bool>& cancel, const ExtractOptions& = {});

}  // namespace echo::dist
