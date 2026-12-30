// ComponentLOD, whose SLOD element
// holds its own entries table (re-based by append_flat_part), then BalanceSettings, each part on its
// own base. Neither has an actor-nodeid field.
#include "layout_groups.hpp"

namespace echo::registry::detail {

FlatTableGroup component_lod_table_group() noexcept;      // component_lod_layouts.cpp
FlatTableGroup balance_settings_table_group() noexcept;   // balance_layouts.cpp

LayoutGroup layout_group_k1b_c() noexcept {
    static const FlatTableGroup parts[] = {component_lod_table_group(), balance_settings_table_group()};
    return {"k1b-c", 3, parts, {}};
}

}  // namespace echo::registry::detail
