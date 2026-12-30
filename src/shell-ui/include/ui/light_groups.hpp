#pragma once

#include <ui/inspect.hpp>

namespace echo::ui {

// The 16 light groups (a light reaches a surface only where their LightMaskBitFlags meet, ps_09.ll) under the
// names the level data gives them. The last item covers every remaining bit.
inline constexpr inspect::EnumItem kLightGroupItems[] = {
    {0x0001u, "Level props", "Static props and characters: stock static props and imported static props carry this group."},
    {0x0002u, "Stock sun group",
     "The one group stock arenas' suns reach. Their static props lack it, so a stock sun lights none of them."},
    {0x0100u, "Movable props", "Movable models: imported movable props carry this group."},
    {0xFEFCu, "Other groups", "The 13 remaining groups, which stock levels leave unused."},
};

}  // namespace echo::ui
