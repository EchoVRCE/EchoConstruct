#include <echo/codecs/texture_format_census.hpp>

#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>

namespace echo::codecs {

const InputFormat* census_input_format(u64 shaderset, u32 element, u64 input) {
    const std::span<const InputFormat> rows = texture_format_census();
    const auto key = std::make_tuple(shaderset, element, input);
    const auto it = std::lower_bound(rows.begin(), rows.end(), key, [](const InputFormat& r, const auto& k) {
        return std::make_tuple(r.shaderset, r.element, r.input) < k;
    });
    return it != rows.end() && std::make_tuple(it->shaderset, it->element, it->input) == key ? &*it : nullptr;
}

std::optional<u32> census_input_format_any_row(u64 input) {
    static const std::unordered_map<u64, u32> by_input = [] {
        std::unordered_map<u64, std::map<u32, u32>> votes;
        for (const InputFormat& r : texture_format_census()) ++votes[r.input][r.dxgi_format];
        std::unordered_map<u64, u32> winner;
        for (const auto& [name, counts] : votes) {
            // std::map iterates formats in ascending order, so the first strict maximum is the lowest code.
            const auto best = std::max_element(counts.begin(), counts.end(),
                                               [](const auto& a, const auto& b) { return a.second < b.second; });
            winner[name] = best->first;
        }
        return winner;
    }();
    const auto it = by_input.find(input);
    return it == by_input.end() ? std::nullopt : std::optional<u32>(it->second);
}

}  // namespace echo::codecs
