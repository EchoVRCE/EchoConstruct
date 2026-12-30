#include <echo/foundation/keys.hpp>
#include <echo/foundation/scoped_key_names.hpp>

namespace echo::keys {

Result<MapScopedKey> map_scoped(std::string_view map_name, std::string_view local_name) {
    if (map_name.empty() || local_name.empty() || map_name.find('/') != std::string_view::npos) {
        return std::vector<Diagnostic>{{Severity::Blocking, "KEYS.MAP_SCOPED.NAME",
                                        "A map-scoped key needs a map name without '/' and a "
                                        "non-empty resource name.",
                                        std::string(map_name) + "/" + std::string(local_name), {}}};
    }
    MapScopedKey key;
    key.name.reserve(map_name.size() + 1 + local_name.size());
    key.name.append(map_name).append(1, '/').append(local_name);
    key.hash = rad_hash(key.name);
    foundation::note_map_scoped_name(static_cast<u64>(key.hash), local_name);
    return key;
}

Result<MapScopedKey> override_alias(std::string_view map_name, std::uint64_t stock_name) {
    constexpr char kHex[] = "0123456789abcdef";
    std::string local = "override/";
    for (int shift = 60; shift >= 0; shift -= 4) local += kHex[(stock_name >> shift) & 0xF];
    return map_scoped(map_name, local);
}

Result<LevelDerivedKey> map_settings(std::string_view level_name) {
    if (level_name.empty()) {
        return std::vector<Diagnostic>{{Severity::Blocking, "KEYS.MAP_SETTINGS.NAME",
                                        "A map's settings file needs the map's name.", {}, {}}};
    }
    LevelDerivedKey key;
    key.name.append(level_name).append("_map_settings");
    key.hash = rad_hash(key.name);
    return key;
}

Result<LevelDerivedKey> arena_rules(std::string_view map_name) {
    if (map_name.empty()) {
        return std::vector<Diagnostic>{{Severity::Blocking, "KEYS.ARENA_RULES.NAME",
                                        "A map's own arena rules need the map's name.", {}, {}}};
    }
    LevelDerivedKey key;
    key.name.append(map_name).append("_arena_rules");
    key.hash = rad_hash(key.name);
    return key;
}

}  // namespace echo::keys
