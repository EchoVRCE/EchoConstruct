#pragma once

// Reads a .kfclvl that may come from a stranger: every size, count and offset is checked before memory is taken for it,
// and a damaged file is refused. The file is only read.

#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::dist {

inline constexpr std::string_view kMapFileDamaged = "MAPFILE.DAMAGED";
inline constexpr std::string_view kMapFileQuest = "MAPFILE.QUEST";

struct MapFileParts {
    u64                                    file_bytes{};
    std::string                            manifest;   // manifest.json
    std::map<u64, std::vector<u8>>         scripts;    // overlay/scripts/<asset>.dll, by asset
    std::map<u64, std::vector<u8>>         programs;   // overlay/scripts/<asset>.ecsp, by asset
    std::map<std::string, std::vector<u8>> members;   // the package: overlay/pkg/rad15/win10/...
};

// Refuses kMapFileQuest for a map made for Quest, kMapFileDamaged for anything that is no whole map file, and
// read_map_manifest's sentence for one of another format.
Result<MapFileParts> read_map_file_parts(const std::filesystem::path& kfclvl);

// Calls `take` once for each resource the map adds, one unpacked block in memory at a time. A Status that is not ok
// ends it and comes back.
using MapRowSink = std::function<Status(u64 type, u64 name, std::span<const u8> bytes)>;
Status read_map_file_rows(const MapFileParts&, const MapRowSink& take);

}  // namespace echo::dist
