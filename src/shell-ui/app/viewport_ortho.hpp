#pragma once
#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// View > Top / Front / Side / Perspective (Numpad 7 / 1 / 3 / 5). An axis view is flat (orthographic) and frames the
// selection, or the level when nothing is selected; the wheel zooms it and any turn of the camera goes back to
// perspective.
enum class ViewAxis : u8 { Perspective, Top, Front, Side };
void        set_view_axis(Shell&, ViewAxis);
ViewAxis    view_axis(const Shell&);   // Perspective whenever the camera is not flat
const char* view_axis_name(ViewAxis);  // "Top", ...
// After Frame Selection: a flat view stays flat and frames what F framed.
void reframe_view_axis(Shell&, ViewAxis before);
// The assistant's camera.view, taken once per frame by the viewport.
void take_agent_camera_view(Shell&);

// [ and ] halve and double the move snap step, between these bounds.
inline constexpr f32 kSnapStepMin = 0.01f;
inline constexpr f32 kSnapStepMax = 16.f;
f32  stepped_snap(f32 step, bool finer) noexcept;
void step_snap_grid(Shell&, bool finer);

}  // namespace echo::shell
