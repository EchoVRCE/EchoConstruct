#include <echo/quest/combat_names.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::quest {
namespace {

CombatLevel level_named(std::string_view name, CombatPlace place) {
    return {name, place, static_cast<u64>(rad_hash(name)), static_cast<u64>(rad_hash(std::string(name) + "_lowspec"))};
}

constexpr std::string_view kTables[] = {
#define ECHO_COMBAT_TABLE(name) name,
#include "combat_names.inc"
#undef ECHO_COMBAT_TABLE
};
static_assert(std::ranges::is_sorted(kTables));

}  // namespace

const CombatLevel* combat_level(u64 level) {
    static const CombatLevel levels[] = {
#define ECHO_COMBAT_LEVEL(name, place) level_named(name, CombatPlace::place),
#include "combat_names.inc"
#undef ECHO_COMBAT_LEVEL
    };
    const auto at = std::ranges::find_if(levels, [&](const CombatLevel& l) { return l.pc == level || l.quest == level; });
    return at == std::end(levels) ? nullptr : at;
}

std::span<const std::string_view> combat_pack_tables() { return kTables; }

Result<std::optional<CombatLayer>> combat_layer_for(u64 made_from, const std::filesystem::path& folder) {
    if (combat_level(made_from) == nullptr) return std::optional<CombatLayer>{};
    Result<CombatLayer> layer = open_combat_layer(folder);
    if (!layer.has_value()) return std::vector<Diagnostic>(layer.diagnostics().begin(), layer.diagnostics().end());
    return std::optional(std::move(layer.value()));
}

}  // namespace echo::quest
