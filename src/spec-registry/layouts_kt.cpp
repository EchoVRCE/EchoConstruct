// FROMSCRATCH KT owns this file (ownership exception): the two
// tables the arena_tubes members own, ActorLOD and SharedCanvasUI, and SharedCanvasUI's actor
// reference, +0x30.
#include "layout_groups.hpp"

namespace echo::registry::detail {

FlatTableGroup tube_table_group() noexcept;   // tube_layouts.cpp

LayoutGroup layout_group_kt() noexcept {
    static const FlatTableGroup parts[] = {tube_table_group()};
    static const ActorRefDecl refs[] = {{"CSharedCanvasUICRWin10", "canvasuiactor.nodeid"}};   // +0x30
    return {"kt", 4, parts, refs};
}

}  // namespace echo::registry::detail
