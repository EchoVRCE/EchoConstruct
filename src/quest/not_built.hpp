#pragma once
// The refusal every unbuilt seam returns (QUEST_EXPORT_DESIGN §12): loud, Blocking, and naming its owner.
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/emit_quest.hpp>

namespace echo::quest::detail {

inline std::vector<Diagnostic> not_built(std::string_view function, std::string_view packet) {
    return {Diagnostic{Severity::Blocking, std::string(kNotBuilt),
                       std::string(function) + " is not built yet (Quest export " + std::string(packet) + ")",
                       std::string(function), std::nullopt}};
}

}  // namespace echo::quest::detail
