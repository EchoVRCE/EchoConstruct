#pragma once

#include <optional>
#include <string>

#include <ui/scene_groups.hpp>

namespace echo::agent {

// view.frame's note for the agent panel's chip: what was framed, and the view Back returns to.
struct FramedView {
    std::string                   what;   // "Door A", "Door A, Door B, Lamp +2 more"; a hidden object says "(hidden)"
    std::optional<ui::CameraPose> back;   // none when the viewport had not drawn yet
};
void                      note_framed_view(FramedView);
std::optional<FramedView> take_framed_view();

inline bool g_mutant_ops6_frame_no_chip = false;   // view.frame moves the camera but leaves no note for the chip

}  // namespace echo::agent
