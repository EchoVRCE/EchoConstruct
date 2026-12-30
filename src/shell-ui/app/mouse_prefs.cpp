#include "mouse_prefs.hpp"

#include "prefs_hooks.hpp"

namespace echo::shell {

const MousePrefs& mouse_prefs(const Shell&) { return interface_prefs().mouse; }

}  // namespace echo::shell
