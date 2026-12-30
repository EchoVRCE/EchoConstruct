#pragma once

// What a stock level is to a level session, and what that makes a map that replaces it. Shared by the
// editor (StockIndex, export warnings) and EchoMapLoader (stock_levels.hpp, LevelSession), so it names
// nothing but the standard library; the loader includes it by path like kfclvl_format.hpp.
//
// registry/level_session_roles.tsv: one row per stock roster level, tab-separated, '#' lines are
// comments, the first other line is the header, and these are its columns:
//   level_hash   16 lowercase hex, the roster hash
//   name         the roster name
//   role         play | session | parent | sublevel   (role_token)
//   parent_hash  16 lowercase hex, the level it loads under; 16 zeros only for the root
//   loader_hash  16 lowercase hex, the level whose load brings it in: parent_hash, except a sub-level that
//                a sibling loads (stock_level_companions lists a level's sub-levels by this column)
//   host_hash    16 lowercase hex, the level whose runtime load brings it in additively and which Play
//                launches to test it; 16 zeros for none (level_family.hpp reads it, the loader does not)
//   evidence     free text: the log line or fact that settles the role
// The root is role `session` with parent 0. tools/gen_stock_levels.py (P1b) turns the file into the
// loader's constexpr table; StockIndex (P3a) reads it at export.
//
// registry/level_json_reads.tsv: the JsonConfig keys each stock level reads (re-audit N1, P0b-N1b).
//   level_hash   16 lowercase hex
//   key          16 lowercase hex, a JsonConfig registry key
//   source       cr | map_settings | arena_rules   (a CJsonConfigCR entry of the level, the native
//                <level>_map_settings query, the balance host's mp_arena_rules query)
// A modded registry entry that outlived its level conflicts at a later play fire only when its key is
// among the reads of that fire's chain.

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace echo::levels {

enum class StockRole : std::uint8_t { Play, Session, Parent, SubLevel };

// How long a replacement of a stock level is live:
//   Play    the replacement of a play level, and every custom map: live from its top-level play fire
//           (or the -level pre-arm) until its gamespace unloads, a SESSION fire outside the pre-arm
//           window, or another play fire. A Play-scoped REPLACEMENT is also live, bound to that
//           gamespace, at any other load of its level (parent, sub-level): R7, re-audit N2.
//   Load    parent and sub-level replacements: live from any fire of the level, any origin, until
//           every gamespace it was activated for has unloaded.
//   Process root and session replacements: live from the first fire at which the map's adds are
//           merged, for the life of the process.
enum class Scope : std::uint8_t { Play, Load, Process };

constexpr Scope replacement_scope(StockRole role) noexcept {
    switch (role) {
        case StockRole::Play:     return Scope::Play;
        case StockRole::Parent:
        case StockRole::SubLevel: return Scope::Load;
        case StockRole::Session:  return Scope::Process;
    }
    return Scope::Process;
}

inline constexpr std::array<std::string_view, 4> kRoleTokens{"play", "session", "parent", "sublevel"};
inline constexpr std::array<std::string_view, 3> kScopeTokens{"play", "load", "process"};

constexpr std::string_view role_token(StockRole role) noexcept { return kRoleTokens[static_cast<std::size_t>(role)]; }
constexpr std::string_view scope_token(Scope scope) noexcept { return kScopeTokens[static_cast<std::size_t>(scope)]; }

constexpr std::optional<StockRole> parse_role(std::string_view token) noexcept {
    for (std::size_t i = 0; i < kRoleTokens.size(); ++i) {
        if (kRoleTokens[i] == token) return static_cast<StockRole>(i);
    }
    return std::nullopt;
}

inline constexpr std::array<std::string_view, 7> kRolesColumns{"level_hash", "name", "role", "parent_hash", "loader_hash", "host_hash", "evidence"};
inline constexpr std::array<std::string_view, 3> kJsonReadsColumns{"level_hash", "key", "source"};
inline constexpr std::array<std::string_view, 3> kJsonReadSources{"cr", "map_settings", "arena_rules"};

}  // namespace echo::levels
