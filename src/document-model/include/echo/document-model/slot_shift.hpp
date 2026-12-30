#pragma once

#include <vector>

#include <echo/document-model/document.hpp>

namespace echo::model {

// PERF_TABLES §3.11. One renumbered system: every slot at or past `first_affected` moves by the count of `moved`
// slots below it (down: a leave frees them; up: an enter takes them back).
struct SlotShift {
    CsNameHash       system{};       // 0 with actor_slot = true for the dense actor slot
    bool             actor_slot{};
    bool             up{};           // up = enter (undo of a delete), down = leave
    std::vector<u32> moved;          // sorted; exactly SlotSets' list for this system (commands.cpp:240-245)
    u32              first_affected{};
};

}  // namespace echo::model
