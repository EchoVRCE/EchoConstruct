// The six presentation and sound
// tables of presentation_layouts.cpp and their actor references (ButtonInteract +0xF8, the payload track links).
#include "layout_groups.hpp"

namespace echo::registry::detail {

FlatTableGroup presentation_table_group() noexcept;   // presentation_layouts.cpp

LayoutGroup layout_group_k1b_b() noexcept {
    static const FlatTableGroup parts[] = {presentation_table_group()};
    static const ActorRefDecl refs[] = {
        {"CR15ButtonInteractCRWin10", "actor.nodeid"},              // +0xF8
        {"CR15NetTrackMoverCRWin10", "starttrackpoint.nodeid"},     // +0x20
        {"CR15TrackPointCRWin10", "nexttrack.nodeid"},              // +0x28, all ones on the end goal
    };
    return {"k1b-b", 2, parts, refs};
}

}  // namespace echo::registry::detail
