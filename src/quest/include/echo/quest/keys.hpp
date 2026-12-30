#pragma once
// The two key spaces of a Quest import. A row keeps its name across platforms; only the type hash changes,
// through platform's generated swap table (Q1). Distinct types so an Android key can never index a Win10 map.
#include <compare>
#include <optional>

#include <echo_contracts.hpp>

namespace echo::quest {

struct AndroidKey {
    u64 type{}, name{};
    auto operator<=>(const AndroidKey&) const = default;
};
struct Win10Key {
    u64 type{}, name{};
    auto operator<=>(const Win10Key&) const = default;
};

// CPU and GPU-sidecar types alike. nullopt: the type has no row in the swap table (a GAP).
std::optional<Win10Key>   to_win10(AndroidKey) noexcept;
std::optional<AndroidKey> to_android(Win10Key) noexcept;

}  // namespace echo::quest
