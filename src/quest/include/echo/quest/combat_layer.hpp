#pragma once
// The Quest game has no combat levels and no combat scripts: EVR-Runtime's combat pack brings them. This PC holds a copy of
// the one on the user's own headset (copy_combat_pack, headset_link.hpp), in the runtime's folder layout:
//   pack.json, data/rad15/android/manifests/<16 hex>, data/rad15/android/packages/<16 hex>_<n>
// Its libraries stay on the headset; pack.json names them. Nothing of the pack goes into an export.
#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/quest/quest_content_pack.hpp>

namespace echo::quest {

struct CombatLayer {
    std::filesystem::path              folder;
    std::string                        version;
    std::array<u8, 32>                 pack_json_sha{};
    std::vector<u64>                   scripts;          // sorted
    std::map<std::string, std::string> base_manifests;   // name -> sha256 of the game's manifest the pack was made from
};

// Where the copy lies on this PC.
std::filesystem::path combat_layer_folder();
// The copy in `folder`, every data file there with its size. The sha256 of each file was checked when it was copied.
// QUEST.COMBAT.NONE when there is no whole copy.
Result<CombatLayer> open_combat_layer(const std::filesystem::path& folder);

// "This map needs" + " Echo Combat from EVR-Runtime. Turn it on, ..."
std::string combat_needed(std::string_view who);

// pack.json of the runtime's combat pack. No file it lists can lie outside the pack's folder.
Result<ContentPack> parse_combat_pack(std::string_view json);
bool                is_combat_data(std::string_view member);   // a manifest or a package part

// The levels with their tables, the other data by type and the scripts, as text for a person.
Result<std::string> combat_layer_contents(const CombatLayer&);

}  // namespace echo::quest
