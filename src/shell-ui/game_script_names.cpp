#include <ui/game_script_names.hpp>

#include <algorithm>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/level_hash_sites.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/names.hpp>

namespace echo::ui {
namespace {

std::string sha256_of(std::span<const u8> bytes) {
    const Result<model::Sha256> digest = persist::sha256(bytes);
    return digest.has_value() ? persist::sha256_hex(digest.value()) : std::string();
}

// The game's own file, or nothing when the one here is not the game's.
std::optional<std::vector<u8>> untouched(const kfclvl::GameScript& script, const std::filesystem::path& corpus) {
    Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(corpus, script.asset);
    if (!dll.has_value() || !dll.value() || sha256_of(*dll.value()) != script.sha256) return std::nullopt;
    return std::move(*dll.value());
}

// The level names `dll` holds where the game's script holds others.
std::optional<std::vector<kfclvl::LevelRename>> renames_between(std::span<const u8> game, std::span<const u8> dll, std::string_view map_name,
                                                                const NameTable& names) {
    std::vector<level_hash::RawRange> code;
    if (level_hash::executable_ranges(game, code) != nullptr) return std::nullopt;
    std::vector<kfclvl::LevelRename> out;
    for (const u64 level : names.roster_levels()) {
        const level_hash::Sites sites = level_hash::find_sites(game, code, level);
        if (sites.immediates.empty()) continue;
        const u64 to = level_hash::read_le<u64>(dll, sites.immediates.front());
        if (to == level) continue;
        std::string name(to == static_cast<u64>(rad_hash(map_name)) ? std::string(map_name) : std::string(names.lookup(to)));
        if (!kfclvl::is_valid_map_name(name)) return std::nullopt;
        out.push_back({std::string(names.lookup(level)), std::move(name)});
    }
    std::ranges::sort(out, {}, &kfclvl::LevelRename::from);
    return out;
}

}  // namespace

std::optional<GameScriptUse> game_script_use(std::span<const u8> dll, u64 likely, const std::filesystem::path& corpus, std::string_view map_name,
                                             const NameTable& names) {
    const auto as_script = [&](const kfclvl::GameScript& script) -> std::optional<GameScriptUse> {
        if (script.size != dll.size()) return std::nullopt;
        std::optional<std::vector<u8>> game = untouched(script, corpus);
        if (!game) return std::nullopt;
        std::optional<std::vector<kfclvl::LevelRename>> renames = renames_between(*game, dll, map_name, names);
        if (!renames || (!renames->empty() && kfclvl::rename_levels(*game, *renames) != nullptr)) return std::nullopt;
        if (!std::ranges::equal(*game, dll)) return std::nullopt;
        return GameScriptUse{script.asset, std::move(*renames)};
    };
    if (const kfclvl::GameScript* script = kfclvl::find_game_script(kfclvl::kGameScripts, likely)) {
        if (std::optional<GameScriptUse> use = as_script(*script)) return use;
    }
    for (const kfclvl::GameScript& script : kfclvl::kGameScripts) {
        if (std::optional<GameScriptUse> use = as_script(script)) return use;
    }
    return std::nullopt;
}

std::optional<std::vector<u8>> game_script_dll(const GameScriptUse& use, std::string_view sha256, const std::filesystem::path& corpus) {
    const kfclvl::GameScript* script = kfclvl::find_game_script(kfclvl::kGameScripts, use.source);
    if (script == nullptr) return std::nullopt;
    // As the player's loader does: a script changed on this computer is used as it is, and only an original must match.
    Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(corpus, script->asset);
    if (!dll.has_value() || !dll.value()) return std::nullopt;
    const bool original = sha256_of(*dll.value()) == script->sha256;
    if (!use.level_from.empty() && kfclvl::rename_levels(*dll.value(), use.level_from) != nullptr) return std::nullopt;
    if (original && sha256_of(*dll.value()) != sha256) return std::nullopt;
    return std::move(*dll.value());
}

}  // namespace echo::ui
