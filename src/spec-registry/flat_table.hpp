#pragma once

#include <echo/spec-registry/registry.hpp>

#include <span>
#include <string_view>

namespace echo::registry::detail {

struct FlatTable {
    std::string_view   type_name;
    std::string_view   engine_struct;
    const ElementSpec* record;   // its children name elements by index into the group's child_elements
};

// One file's tables. Child elements (and their own children) index child_elements; registration
// re-bases them into cr_elements().
struct FlatTableGroup {
    std::span<const FlatTable>   tables;
    std::span<const ElementSpec> child_elements;
};

}  // namespace echo::registry::detail
