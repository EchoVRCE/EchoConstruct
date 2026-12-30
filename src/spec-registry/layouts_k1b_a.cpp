// The 15 flat combat tables of
// combat_layouts.cpp and their actor references, NetGun +0x50/+0x68 and AutoTarget +0x50.
#include "combat_layouts.hpp"
#include "layout_groups.hpp"

#include <echo/spec-registry/combat_tables.hpp>

namespace echo::registry::detail {

LayoutGroup layout_group_k1b_a() noexcept {
    static const FlatTableGroup parts[] = {{combat_tables(), {}}};
    static const ActorRefDecl refs[] = {
        {kNetGunType, "muzzletransform_nodeid"},         // +0x50
        {kNetGunType, "bulletinstance_nodeid"},          // +0x68
        {kNetAutoTargetType, "bulletinstance_nodeid"},   // +0x50
    };
    return {"k1b-a", 1, parts, refs};
}

}  // namespace echo::registry::detail
