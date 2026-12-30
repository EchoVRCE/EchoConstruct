#pragma once
// The game's combat levels, and which maps may lean on EVR-Runtime's combat pack. A map made from an arena or a lobby
// never does: players without Echo Combat load it too.
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>

#include <echo/quest/combat_layer.hpp>
#include <echo_contracts.hpp>

namespace echo::quest {

enum class CombatPlace : u8 { CapturePoint, Payload, WarRoom, LobbyWing, Part };   // Part: a room or section of a map

struct CombatLevel {
    std::string_view name;           // on PC; the Quest game loads <name>_lowspec
    CombatPlace      place;
    u64              pc{}, quest{};  // the hashes of both names
};
// Null for any other level. `level` is a name's hash, PC or Quest.
const CombatLevel* combat_level(u64 level);

// The level tables the combat pack changes, by type name, sorted.
std::span<const std::string_view> combat_pack_tables();

// The combat pack for a map made from `made_from`: nothing unless that is a combat level, else the pack in `folder`.
// Refuses what open_combat_layer refuses when a combat map has no pack to lean on.
Result<std::optional<CombatLayer>> combat_layer_for(u64 made_from, const std::filesystem::path& folder);

}  // namespace echo::quest
