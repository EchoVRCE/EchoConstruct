#include <echo/platform/platform.hpp>
#include <echo/platform/module.hpp>

#include <echo/foundation/module.hpp>

#include <algorithm>

namespace echo::modules {

const char* platform() {
    (void)foundation();
    return "platform";
}

}  // namespace echo::modules

namespace echo::platform {
namespace {

#include "platform_types.inc"

constexpr bool sorted_unique(std::span<const TypeSwap> rows) {
    for (std::size_t i = 1; i < rows.size(); ++i)
        if (rows[i - 1].win10 >= rows[i].win10) return false;
    return true;
}
static_assert(sorted_unique(kTypeSwaps), "platform_types.inc: kTypeSwaps must be sorted by a unique Win10 hash");
static_assert(sorted_unique(kSidecarSwaps), "platform_types.inc: kSidecarSwaps must be sorted by a unique Win10 hash");

std::optional<u64> swap(std::span<const TypeSwap> rows, u64 win10_hash, Platform target) noexcept {
    if (target == Platform::Win10) return win10_hash;
    const auto it = std::lower_bound(rows.begin(), rows.end(), win10_hash,
                                     [](const TypeSwap& row, u64 key) { return row.win10 < key; });
    if (it == rows.end() || it->win10 != win10_hash) return std::nullopt;
    return it->android;
}

}  // namespace

std::string_view platform_suffix(Platform p) noexcept { return p == Platform::Android ? "Android" : "Win10"; }

std::string_view platform_dir(Platform p) noexcept { return p == Platform::Android ? "android" : "win10"; }

std::optional<u64> retype(u64 win10_hash, Platform target) noexcept { return swap(kTypeSwaps, win10_hash, target); }

std::optional<u64> retype_sidecar(u64 win10_gpu_hash, Platform target) noexcept {
    return swap(kSidecarSwaps, win10_gpu_hash, target);
}

std::span<const TypeSwap> type_swaps() noexcept { return kTypeSwaps; }

std::span<const TypeSwap> sidecar_swaps() noexcept { return kSidecarSwaps; }

}  // namespace echo::platform
