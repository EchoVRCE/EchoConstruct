#pragma once

#include "physics_layouts.hpp"

#include <span>

namespace echo::registry::detail {

std::span<const FlatTable> combat_tables() noexcept;

}  // namespace echo::registry::detail
