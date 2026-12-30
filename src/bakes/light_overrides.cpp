// BAKE_LIGHTS_AUTHORING F14: a LightAssignment override follows its light from the stored row to the output row.
#include <algorithm>
#include <string>
#include <unordered_map>

#include <echo/bakes/bake_types.hpp>

namespace echo::bakes {

Result<std::vector<std::pair<u32, LightRule>>> remap_overrides(const LightAssignment& assignment,
                                                               std::span<const std::optional<u32>> stock_identity) {
    using Overrides = std::vector<std::pair<u32, LightRule>>;
    std::unordered_map<u32, u32> output_of_stored;
    output_of_stored.reserve(stock_identity.size());
    for (u32 out = 0; out < stock_identity.size(); ++out) {
        if (!stock_identity[out]) continue;
        if (!output_of_stored.emplace(*stock_identity[out], out).second) {
            return Result<Overrides>(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.OVERRIDE_IDENTITY",
                 "Lights " + std::to_string(output_of_stored.at(*stock_identity[out])) + " and " + std::to_string(out)
                     + " both claim stored light row " + std::to_string(*stock_identity[out])
                     + ", so its light override has no single light to follow.",
                 "LightAssignment", {}}});
        }
    }
    Overrides remapped;
    remapped.reserve(assignment.overrides.size());
    std::vector<Diagnostic> dropped;
    for (const auto& [stored, rule] : assignment.overrides) {
        if (const auto out = output_of_stored.find(stored); out != output_of_stored.end()) {
            remapped.emplace_back(out->second, rule);
        } else {
            dropped.push_back({Severity::Info, "BAKE.OVERRIDE_DROPPED",
                               "The light override for stored light row " + std::to_string(stored)
                                   + " was dropped: that light was deleted.",
                               "LightAssignment", {}});
        }
    }
    std::sort(remapped.begin(), remapped.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    Result<Overrides> out(std::move(remapped));
    for (Diagnostic& d : dropped) out.add(std::move(d));
    return out;
}

}  // namespace echo::bakes
