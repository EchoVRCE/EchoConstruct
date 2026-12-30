#pragma once

#include <string>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::foundation { class HexKey; }

namespace echo::keys {

// The engine name and hash of a resource a map authors (script DLLs, imported meshes and textures,
// anything a starter template instantiates). Every map-authored key goes through here, so two
// community maps built from the same template never collide on a key.
struct MapScopedKey {
    std::string name;   // "<map_name>/<local_name>"
    Symbol64    hash{};
};

// Refuses an empty name on either side and a map name containing '/', either of which would let
// two different (map, local) pairs produce one key.
Result<MapScopedKey> map_scoped(std::string_view map_name, std::string_view local_name);
// The same key with the local name "<prefix><key's spelling><suffix>", so a K spelling never leaves foundation.
Result<MapScopedKey> map_scoped(std::string_view map_name, std::string_view prefix, const foundation::HexKey& key,
                                std::string_view suffix = {});

// The key a map ships a changed stock resource under (D2c section 9): map_scoped(map_name,
// "override/" + the stock name as 16 lowercase hex digits). Name-only, so every type row of one stock
// name shares the alias. The loader reads aliases from the manifest and never calls this.
Result<MapScopedKey> override_alias(std::string_view map_name, std::uint64_t stock_name);

// A resource the engine finds by a name it derives from the level's own name. Not map_scoped: the
// engine never asks for "<map>/<local>".
struct LevelDerivedKey {
    std::string name;
    Symbol64    hash{};
};

// The combat rules' balance file for `level_name`: the engine continue-hashes "_map_settings" onto
// the level's symbol, so the name is "<level>_map_settings" and is map-unique
// because the level name is. Refuses an empty level name.
Result<LevelDerivedKey> map_settings(std::string_view level_name);

// A map's own arena rules, "<map>_arena_rules": the rules import reads it in place of the shared
// mp_arena_rules and the export writes it again. Refuses an empty map name.
Result<LevelDerivedKey> arena_rules(std::string_view map_name);

}  // namespace echo::keys
