#pragma once
#include <echo/foundation/primitives.hpp>

namespace echo::agent {

// camera.view leaves its request here; the editor's viewport takes it on its next frame. A headless rig has no
// viewport, so its requests are never taken.
enum class CameraViewRequest : u8 { None, Perspective, Top, Front, Side };
CameraViewRequest take_camera_view_request() noexcept;

}  // namespace echo::agent
