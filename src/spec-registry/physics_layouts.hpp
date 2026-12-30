#pragma once

#include "flat_table.hpp"

#include <span>
#include <string_view>

namespace echo::registry::detail {

std::span<const FlatTable>   physics_tables() noexcept;
std::span<const ElementSpec> physics_child_elements() noexcept;

}  // namespace echo::registry::detail
