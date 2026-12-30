#include <echo/document-model/gameplay.hpp>

#include "tables.hpp"

namespace echo::model::gameplay::detail {

// The arena disc: the frisbee row the game_frisbee lookups drive, and the flag row the goals (flag bases)
// score with. A combat grenade flies on a frisbee row too, without the flag. gameplay_identity's "the disc",
// which the arena checklist and the kits' Missing-only skip count, is this rule. The stock arena parks a second object
// with both rows below its floor, without the network physics of the disc players throw: a map isn't playable with it.
bool is_disc(const Actor& actor) noexcept {
    constexpr u64 kArenaParkedDisc = 0x1DF6455A4E706D30ull;
    return static_cast<u64>(actor.nodeid) != kArenaParkedDisc && component(actor, frisbee_table().system) != nullptr
           && component(actor, flag_table().system) != nullptr;
}

}  // namespace echo::model::gameplay::detail
