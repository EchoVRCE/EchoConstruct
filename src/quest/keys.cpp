#include <echo/quest/keys.hpp>

#include <algorithm>
#include <span>
#include <vector>

#include <echo/platform/platform.hpp>

namespace echo::quest {
namespace {

struct TypePair {
    u64 from, to;
};

std::vector<TypePair> sorted_pairs(bool android_to_win10) {
    std::vector<TypePair> pairs;
    for (std::span<const platform::TypeSwap> table : {platform::type_swaps(), platform::sidecar_swaps()}) {
        for (const platform::TypeSwap& s : table) {
            pairs.push_back(android_to_win10 ? TypePair{s.android, s.win10} : TypePair{s.win10, s.android});
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const TypePair& a, const TypePair& b) { return a.from < b.from; });
    return pairs;
}

std::optional<u64> lookup(const std::vector<TypePair>& pairs, u64 from) noexcept {
    const auto it = std::lower_bound(pairs.begin(), pairs.end(), from, [](const TypePair& p, u64 v) { return p.from < v; });
    if (it == pairs.end() || it->from != from) return std::nullopt;
    return it->to;
}

}  // namespace

std::optional<Win10Key> to_win10(AndroidKey key) noexcept {
    static const std::vector<TypePair> pairs = sorted_pairs(true);
    const std::optional<u64> type = lookup(pairs, key.type);
    if (!type) return std::nullopt;
    return Win10Key{*type, key.name};
}

std::optional<AndroidKey> to_android(Win10Key key) noexcept {
    static const std::vector<TypePair> pairs = sorted_pairs(false);
    const std::optional<u64> type = lookup(pairs, key.type);
    if (!type) return std::nullopt;
    return AndroidKey{*type, key.name};
}

}  // namespace echo::quest
