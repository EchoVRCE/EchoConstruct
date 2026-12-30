#pragma once

namespace echo::shell {

struct Shell;

// Preferences > Interface > Mouse; speeds are multipliers from kMinMouseSpeed to kMaxMouseSpeed (prefs_hooks.hpp).
struct MousePrefs { bool invert_y = false; float orbit_speed = 1.f, fly_speed = 1.f; };
const MousePrefs& mouse_prefs(const Shell&);

}  // namespace echo::shell
