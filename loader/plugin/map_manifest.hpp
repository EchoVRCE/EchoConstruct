#pragma once

// manifest.json of a .kfclvl (format 2), parsed into plain structs. The format is written down in
// src/distribution/include/echo/distribution/kfclvl_format.hpp.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/game_script.hpp>
#include <echo/distribution/kfclvl_format.hpp>

namespace echo::maploader {

struct ResourceRow {
    std::uint64_t type{};
    std::uint64_t name{};
    std::uint64_t size{};
    std::string   sha256;
};

struct PackageInfo {
    std::uint64_t            hash{};
    std::uint32_t            parts{};
    std::vector<ResourceRow> rows;
};

// docs/formats/map_scripts.md. Dll is a row of an older map, which names no kind.
enum class ScriptKind : std::uint8_t { Game, Program, Dll };

struct ScriptInfo {
    std::uint64_t asset{};
    ScriptKind    kind = ScriptKind::Dll;
    std::string   sha256;                          // of the file the game loads (Game: when the player's script is the original)
    std::uint64_t source{};                        // Game: the game's own script
    std::vector<kfclvl::LevelRename> level_from;   // Game
    bool          is_override{};                   // Dll, Program: replaces a script of the game while the map is live
    std::uint64_t size{};                          // Dll

    // The game loads its own file; the map only counts on it.
    bool is_the_games_file() const noexcept { return kind == ScriptKind::Game && asset == source; }
};

struct MemberInfo {
    std::string   path;
    std::uint64_t size{};
    std::string   sha256;
};

// The optional "engine_limits" object: engine capacities a large map asks the loader to raise. 0 is
// stock. These are advisory: a malformed entry is dropped (and described in the manifest's
// engine_limits_notes), never a reason to refuse the map.
struct EngineLimitsRequest {
    std::uint64_t thread_scratch_mb{};
    std::uint64_t physics_zone_stack_mb{};
    std::uint64_t stack_max_allocs{};
};

struct MapManifest {
    std::string                name;
    std::uint64_t              level_hash{};
    std::string                parent;
    std::vector<std::string>   gametypes;
    std::string                author;
    std::string                version;
    std::uint32_t              loader_min{};
    std::uint32_t              loader_max{};
    std::optional<PackageInfo> adds;        // always set by the format-2 reader
    std::uint64_t                                parent_hash{};
    bool                                         replaces_stock{};
    std::uint64_t                                clone_source_hash{};   // 0 = not a clone
    std::vector<kfclvl::format2::OverrideEntry>  override_entries;      // sorted by (type, name)
    std::vector<kfclvl::format2::ConfigRedirect> config_redirects;
    std::vector<ScriptInfo>    scripts;
    std::vector<MemberInfo>    members;
    EngineLimitsRequest        engine_limits;
    std::vector<std::string>   engine_limits_notes;
    std::string                submode;   // "" | kfclvl::kSubmodePayload | kfclvl::kSubmodeCapturePoint
    std::vector<std::string>   unknown_keys;   // top-level keys after every known one, skipped (a later format's)

    const MemberInfo* member(std::string_view path) const noexcept;
};

struct StockLevel;

// The refusal of a map file whose manifest.json says a format other than 2: the one sentence of
// kfclvl::format2::wrong_format_sentence, which the caller logs and queues as an in-game notice (M5).
// Nothing for format 2, or for text without a readable leading "format" (parse_map_manifest refuses it).
std::optional<std::string> wrong_format_refusal(std::string_view file_name, std::string_view json);

// Parses and validates format 2 (design section 10.2, everything that needs no stock roster). On
// failure returns false with a sentence in `error`.
bool parse_map_manifest(std::string_view json, MapManifest& out, std::string& error);
// The loader-loads-android must-fail: true lets a manifest whose "platform" is not win10 through.
void accept_any_platform_for_test(bool on) noexcept;

// The section 10.2 checks against the stock roster: replaces_stock is true exactly when level_hash is
// a stock level; parent_hash is a stock level (0 only for a replacement of the root, whose own parent
// is 0); a non-zero clone_source_hash is a stock level.
bool check_stock_levels(const MapManifest& m, std::span<const StockLevel> stock, std::string& error);

// One installed map per level_hash (design section 4.2): the file whose name wins
// kfclvl::format2::pick_precedes is installed, every other file of that level is not.
struct PickCandidate {
    std::string_view file_name;   // UTF-8, as InstalledMap::file_name
    std::uint64_t    level_hash{};
};
struct ShadowedMap {
    std::size_t winner;   // indices into the candidates
    std::size_t loser;
};
// Every loser with its level's winner, by level hash then pick order; the result does not depend on
// the order of `candidates`.
std::vector<ShadowedMap> pick_one_per_level(std::span<const PickCandidate> candidates);
// loader.map.shadowed level=<level_name> using <winner_file> over <loser_file>
std::string shadowed_line(std::string_view level_name, std::string_view winner_file, std::string_view loser_file);

// "0x"-optional 16-digit hex, as manifest.json and engine file names spell hashes.
bool parse_hash16(std::string_view text, std::uint64_t& out) noexcept;
std::string hash16(std::uint64_t value);
// The member with a "program" row's script.
std::string program_member(std::uint64_t asset);

}  // namespace echo::maploader
