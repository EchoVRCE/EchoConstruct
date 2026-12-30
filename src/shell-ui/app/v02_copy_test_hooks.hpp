#pragma once
// The 0.2 copy dialog's state for --selftest-fw-origin (FW 2.7): where its buttons were drawn on the last frame.
#include <filesystem>

namespace echo::shell {

struct V02CopyPopupProbe {
    bool  drawn{}, checked{}, ready{}, asks_replace{};
    float save_x{}, save_y{};         // the centre of "Save copy"
    float replace_x{}, replace_y{};   // the centre of "Replace", while the dialog asks
};

}  // namespace echo::shell
