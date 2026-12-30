#pragma once
// A map names the game's own scripts instead of carrying them (docs/formats/map_scripts.md): which game script a built
// DLL is, and the DLL a row of a map file stands for.
#include <echo_contracts.hpp>
#include <echo/distribution/game_script.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

class NameTable;

struct GameScriptUse {
    u64                              source{};
    std::vector<kfclvl::LevelRename> level_from;
};

// The game's script `dll` is, unchanged or under other level names; the names alone give back every byte. Nothing for
// a script of the map's own. `likely` is looked at first.
std::optional<GameScriptUse> game_script_use(std::span<const u8> dll, u64 likely, const std::filesystem::path& corpus,
                                             std::string_view map_name, const NameTable& names);

// The DLL of a "game" row, made from the game's files on this computer. Nothing when they don't give `sha256`.
std::optional<std::vector<u8>> game_script_dll(const GameScriptUse& use, std::string_view sha256, const std::filesystem::path& corpus);

}  // namespace echo::ui
