#pragma once

// The .nevrmap upload package and the CDN map channel's shared constants: the editor's writer (E1), the
// publisher (E2) and the Publish page (E3) build against this header, and nevr's reader (src/core/map_types.h,
// the PC4 parser) holds the same rules. Frozen: a change here is a change to every packet and to nevr.
// Self-contained on purpose: it names nothing but the standard library.
//
// A .nevrmap is a zip that follows the .kfclvl zip rules (kfclvl_format.hpp), named <id>.<platform>.nevrmap:
//
//   package.json                     always the first member: a nevr-map-package v1 index, one piece per member
//   set/<platform>.nevrres           the map's NEVRRES1 resource set, exactly one
//   scripts/<hash16>.dll             PC script DLLs, sorted by name (Quest: scripts/lib<hash16>.so)
//   recipe/<platform>.bin            the INSERT bytes of the package's diff recipes, present exactly when one inserts
//   thumbnail.png                   optional; the publisher turns it into the manifest's thumbnail pin, so it is
//                                    never an index member
//
// Index member paths are exact (no other member is valid); hashes in names are 16 lowercase hex digits.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace echo::nevrmap {

inline constexpr std::string_view kExtension = ".nevrmap";

inline constexpr std::string_view kPlatformPc = "windows-x86_64";
inline constexpr std::string_view kPlatformQuest = "android-arm64";

// <id>.<platform>.nevrmap: the one platform-to-file-name rule. The writers, the local test staging and the
// publisher all name packages through it (nevr reads <nevr root>\maps\local\<id>.windows-x86_64.nevrmap).
inline std::string nevrmap_file_name(std::string_view id, std::string_view platform) {
    return std::string(id) + "." + std::string(platform) + std::string(kExtension);
}

inline constexpr std::string_view kPackageSchema = "nevr-map-package";
inline constexpr std::string_view kManifestSchema = "nevr-maps-manifest";
inline constexpr int kSchemaVersion = 1;

inline constexpr std::string_view kPackageMember = "package.json";
inline constexpr std::string_view kThumbnailMember = "thumbnail.png";
inline constexpr std::size_t      kThumbnailMaxBytes = 4u << 20;
inline constexpr std::string_view kSetDir = "set/";              // + <platform> + kSetExtension
inline constexpr std::string_view kSetExtension = ".nevrres";
inline constexpr std::string_view kScriptsDir = "scripts/";      // + <hash16>.dll (PC) or lib<hash16>.so (Quest)
inline constexpr std::string_view kPcScriptExtension = ".dll";
inline constexpr std::string_view kQuestScriptPrefix = "lib";
inline constexpr std::string_view kQuestScriptExtension = ".so";
inline constexpr std::size_t kHash16Digits = 16;

inline constexpr std::string_view kRecipeDir = "recipe/";        // + <platform> + kRecipeExtension
inline constexpr std::string_view kRecipeExtension = ".bin";

enum class Role { Set, Script, Recipe };
inline constexpr std::string_view kRoleSet = "set";
inline constexpr std::string_view kRoleScript = "script";
inline constexpr std::string_view kRoleRecipe = "recipe";

inline constexpr std::string_view role_name(Role role) noexcept {
    return role == Role::Set ? kRoleSet : role == Role::Script ? kRoleScript : kRoleRecipe;
}

// Map ids match [a-z][a-z0-9_]{0,54}. 55 characters keep the Quest level name <id>_lowspec within 63.
inline constexpr std::size_t kMaxIdLength = 55;
inline constexpr std::string_view kQuestLevelSuffix = "_lowspec";

inline constexpr bool is_valid_map_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > kMaxIdLength || id[0] < 'a' || id[0] > 'z') return false;
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

inline constexpr std::size_t kMaxConfigAliases = 4;
inline constexpr std::uint64_t kMaxScriptBytes = 16ull << 20;
inline constexpr std::uint64_t kMaxPieceBytes = 128ull << 20;   // nevr refuses a larger piece
inline constexpr std::uint64_t kMaxIndexBytes = 8ull << 20;     // nevr refuses a larger package.json

// Stock-derived assets ship as delta recipes (CDN_DESIGN 5.4); nevr's map_types.h and constants.json hold the same.
// Under kStockBytesMinSize equal bytes are no evidence of stock (every 4-byte script stub would match).
inline constexpr std::size_t kStockBytesMinSize = 64;
inline constexpr std::size_t kStockBlockSize = 4096;
inline constexpr std::size_t kRecipeOpsMax = 65536;
inline constexpr std::uint64_t kRecipeInsertMax = 4ull << 20;   // per recipe, and at most result_size / divisor
inline constexpr std::uint64_t kRecipeMapInsertMax = 64ull << 20;
inline constexpr std::uint64_t kRecipeResultMax = 128ull << 20;
inline constexpr std::uint64_t kRecipeInsertDivisor = 4;
inline constexpr std::uint64_t kStockFingerprintPrime = 0x100000001B3ULL;

// The publisher's piece rule (E2, CDN_DESIGN 4.4). A set is cut after frame f once the piece holds at least
// kMinPiece bytes and sha256(frame f)[0] < kAnchorBelow (one frame in four), or before a frame that would take
// it past kMaxPiece; a larger frame is a piece of its own. Clients only concatenate, so these can change
// without a client release (every map is then re-cut once).
inline constexpr std::uint64_t kMinPiece = 512ull * 1024;
inline constexpr std::uint64_t kMaxPiece = 8ull << 20;
inline constexpr std::uint8_t kAnchorBelow = 64;

// The writer's chunk rule (E1): records sorted by (type, name) close their chunk after a record whose key
// anchors, so a changed record moves frames only up to the next anchor-closed chunk.
inline constexpr int kZstdLevel = 19;

inline constexpr std::uint64_t mix64(std::uint64_t x) noexcept {   // the SplitMix64 finalizer
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}

inline constexpr bool record_closes_chunk(std::uint64_t type, std::uint64_t name) noexcept {
    return (mix64(type ^ ((name << 1) | (name >> 63))) & 7) == 0;
}

// Finding codes (Blocking unless the writer says otherwise).
inline constexpr std::string_view kFindingId = "NEVRMAP.ID";
inline constexpr std::string_view kFindingReplacesStock = "NEVRMAP.REPLACES_STOCK";
inline constexpr std::string_view kFindingStockKeyChanged = "NEVRMAP.STOCK_KEY_CHANGED";
inline constexpr std::string_view kFindingStockBytes = "NEVRMAP.STOCK_BYTES";
inline constexpr std::string_view kFindingScriptOverride = "NEVRMAP.SCRIPT_OVERRIDE";
inline constexpr std::string_view kFindingSubmode = "NEVRMAP.SUBMODE";
inline constexpr std::string_view kFindingEngineLimits = "NEVRMAP.ENGINE_LIMITS";
inline constexpr std::string_view kFindingSoundbank = "NEVRMAP.SOUNDBANK";
inline constexpr std::string_view kFindingConfigKey = "NEVRMAP.CONFIG_KEY";
inline constexpr std::string_view kFindingClone = "NEVRMAP.CLONE";
inline constexpr std::string_view kFindingRecipeCap = "NEVRMAP.RECIPE_CAP";
inline constexpr std::string_view kFindingDerivedStale = "NEVRMAP.DERIVED_STALE";
inline constexpr std::string_view kFindingStockBlocks = "NEVRMAP.STOCK_BLOCKS";
inline constexpr std::string_view kFindingQuestStandin = "NEVRMAP.QUEST_STANDIN";

// The Fix that STOCK_KEY_CHANGED offers: E5's Duplicate asset command. E1 names it, E5 registers its handler.
inline constexpr std::string_view kFixDuplicate = "NEVRMAP_DUPLICATE";

// The one formatter for every hash the writers emit (CODE_AUDIT_EC2 N1). hash_digits: 16 lowercase hex digits, as
// member paths and findings name a hash. hash_hex: "0x" then those digits, the only form nevr's ParseHex64 reads.
inline std::string hash_digits(std::uint64_t v) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (std::size_t i = 16; i-- > 0; v >>= 4) out[i] = kDigits[v & 0xF];
    return out;
}
inline std::string hash_hex(std::uint64_t v) { return "0x" + hash_digits(v); }

}  // namespace echo::nevrmap
