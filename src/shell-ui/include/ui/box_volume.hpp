#pragma once
// B4b box-volume editor (CEventCR, CCheckpointCR, CR15KillVolCR).

namespace echo::ui::inspect {

// Test guard: off binds every box handle to row 0, so a drag on any other box misses (inspect_tests must-fail).
void set_box_volume_row_guard(bool on);

}  // namespace echo::ui::inspect
