#pragma once

// D2c P1c: MapLoader integration. Real format-2 .kfclvl zips on disk: folder choice (-testmap), the
// same-level pick, format-1 and roster refusals and their notices, ADD arbitration, adds mount and
// on_mount_result, override scripts served only while their map is live, pre-arm, the seam through a
// LiveTable, the late-override count, and the replay of real r14 level-load logs (section 12.1 group 6).

#include <cstdint>
#include <span>
#include <string>

struct MapLoaderTally {
    int checks = 0;
    int failures = 0;
};

MapLoaderTally test_d2c_maploader(const std::wstring& base);

// --fixture <root>: alpha.kfclvl and beta.kfclvl under <root>\maps, for loading the real DLL into a
// stand-in host (plugin_static_check.ps1).
bool write_fixture_maps(const std::wstring& root);
inline constexpr std::uint64_t kFixtureBetaLevel = 0xB000000000000001ull;   // beta's level, which the game doesn't have

// --resolve <root> [-testmap]: index <root>'s maps as the DLL would, and resolve every override row and
// config redirect through a LiveTable of each map. Prints one line per entry; 0 when all resolve.
int resolve_installed_maps(const std::wstring& root, bool testmap, bool verbose = true);

// --renamed <game scripts folder> <work folder> <map>...: makes each renamed game script that an older editor wrote into
// the maps again, from the player's file and the names alone, and compares the bytes. 1 when no map holds one.
int check_renamed_copies(const std::wstring& game_folder, const std::wstring& work, std::span<const std::wstring> maps);
