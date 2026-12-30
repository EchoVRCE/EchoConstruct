#pragma once
// The .nevrmap writer (CDN_DESIGN 10.3 E1): one upload package per platform, an ADDITIONAL output beside the
// .kfclvl, which it never changes. A package never carries game bytes: a stock key with the stock bytes and a
// carried stock script are left out (the player has them); a rekeyed stock script and a Duplicate asset copy ship
// as delta recipes the player's client rebuilds from its own game files (nevrmap_rules.hpp, CDN_DESIGN 5.4); and
// everything else that is stock is refused with a finding that names the asset.
// The layout and every name are nevrmap_format.hpp's.
#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <echo/distribution/derived_mark.hpp>
#include <echo/distribution/nevrmap_format.hpp>
#include <echo/distribution/nevrmap_rules.hpp>
#include <echo/distribution/play.hpp>

namespace echo::nevrmap {

using Sha256 = std::array<u8, 32>;
using StockDataVersion = std::array<u8, 8>;   // the first 8 bytes of a stock manifest's sha256 (row 87)

// What the writer asks of the stock game of the package's platform. The editor answers it from its StockIndex
// (E0 adds contains_bytes_sha256 and the stock script list there); the tests answer it from a synthetic index.
class StockFacts {
public:
    virtual ~StockFacts() = default;
    virtual bool         contains(u64 type, u64 name) const = 0;
    virtual Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const = 0;
    // Any stock resource's (decompressed) bytes hash to this.
    virtual bool contains_bytes_sha256(const Sha256&) const = 0;
    // The stock script assets, ascending, and the sha256 of each one's file.
    virtual std::span<const u64>  stock_scripts() const = 0;
    virtual std::optional<Sha256> stock_script_sha256(u64 asset) const = 0;
    // The roster: the stock parent of a stock level (0 for the root), nothing for any other hash.
    virtual std::optional<u64> stock_parent(u64 level) const = 0;
    // CDN E5: a duplicate's stock source, decompressed, from this install; and E0's block check (CDN_DESIGN 5.4).
    virtual Result<std::vector<u8>> stock_bytes(u64 type, u64 name) const = 0;
    // A stock script's DLL (the file stock_script_sha256 hashes), which a rekey recipe edits.
    virtual Result<std::vector<u8>> stock_script_bytes(u64 asset) const = 0;
    virtual std::optional<u64>      find_stock_block(std::span<const u8> bytes) const = 0;
};

struct NevrmapOptions {
    std::string_view    platform;        // kPlatformPc or kPlatformQuest
    Sha256              source_sha256{};   // the map document bytes the export read; ties the platforms (6.5)
    std::string         game_build;
    std::optional<StockDataVersion> stock_data_version;   // nullopt writes ""
    std::vector<Sha256> requires_stock_manifest_sha256;
    std::vector<StockMark> derived_marks;   // CDN E5: the document's derived_from marks, as the editor carries them
    std::vector<u64>    standins;           // CDN E4 (Quest): the assets stood in, sorted; standins[] when not empty
};

// Codes the writer adds to the frozen ones.
inline constexpr std::string_view kFindingPlatform = "NEVRMAP.PLATFORM";
inline constexpr std::string_view kFindingSource = "NEVRMAP.SOURCE";
inline constexpr std::string_view kFindingVersion = "NEVRMAP.VERSION";
inline constexpr std::string_view kFindingScript = "NEVRMAP.SCRIPT";
inline constexpr std::string_view kFindingDuplicateKey = "NEVRMAP.DUPLICATE_KEY";
inline constexpr std::string_view kFindingThumbnail = "NEVRMAP.THUMBNAIL";
inline constexpr std::string_view kFindingParent = "NEVRMAP.PARENT";
inline constexpr std::string_view kFindingConfigAlias = "NEVRMAP.CONFIG_ALIAS";
inline constexpr std::string_view kFindingIndexSize = "NEVRMAP.INDEX_SIZE";

// The CWWiseSoundBankResourceWin10 type. A new bank is refused unless it is the map's own bank of imported sounds,
// named "<map>_sounds" or a salted "<map>_sounds#1".."#15"; that one still passes every stock-bytes check.
inline constexpr u64 kTypeSoundBank = 0x6D358EEF7BB85A98ULL;
// CWWiseSoundBankResourceAndroid: the same rule; the Quest package's own bank is also "<id>_sounds".
inline constexpr u64 kTypeSoundBankAndroid = 0xD9952DD5B4F69AECULL;

// One finding, with what the editor needs to act on it: the asset to go to and, for STOCK_KEY_CHANGED, the Fix
// id (kFixDuplicate) that runs E5's Duplicate asset command on it.
struct NevrmapFinding {
    Diagnostic       diagnostic;
    std::string_view fix;
    u64              type{}, name{};
};

// <id> on PC, <id>_lowspec on Quest (the Quest game appends it to every level it loads). Empty for another platform.
std::string level_name_for(std::string_view id, std::string_view platform);

// Everything that would stop write_nevrmap, gathered without writing anything, so the editor can show the
// reasons (and offer the fixes) before the user exports.
std::vector<NevrmapFinding> nevrmap_findings(const dist::MapFile&, const StockFacts&, std::string_view platform);
// As above, with the document's derived_from marks. The export report: each duplicate and each rekeyed script gets
// an Info finding naming the way it ships (kFindingDerivedRoute: recipe or authored), or the Blocking reason it cannot.
std::vector<NevrmapFinding> nevrmap_findings(const dist::MapFile&, const StockFacts&, std::string_view platform,
                                             std::span<const StockMark> derived_marks);

// Writes <out_dir>/<id>.<platform>.nevrmap (aside, then renamed). Refused with every Blocking finding at once.
// Members: package.json (a nevr-map-package v1 index, one piece per member), set/<platform>.nevrres,
// scripts/<hash16>.dll (Quest: scripts/lib<hash16>.so) ascending, recipe/<platform>.bin when a diff recipe inserts,
// thumbnail.png when the map has one. The index's derived[] and rekeyed[] are sorted by key.
// `scratch_dir` is unused today and kept for the contract. Runs on the caller's thread: call it from a worker.
Result<std::filesystem::path> write_nevrmap(const dist::MapFile&, const StockFacts&, const NevrmapOptions&,
                                            const std::filesystem::path& scratch_dir, const std::filesystem::path& out_dir);

}  // namespace echo::nevrmap
