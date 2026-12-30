#include "debug_view.hpp"

#include <string>

#include "command_hooks.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

std::string unavailable(const Shell& s) { return s.controller.session().is_open() ? "" : "Open a level first."; }

bool choose(Shell& s, DebugView view) {
    set_debug_view(view);
    if (s.renderer) s.renderer->set_debug_view(debug_view());
    return true;
}
bool run_off(Shell& s) { return choose(s, DebugView::Off); }
bool run_wireframe(Shell& s) { return choose(s, DebugView::Wireframe); }
bool run_unlit(Shell& s) { return choose(s, DebugView::Unlit); }
bool run_normals(Shell& s) { return choose(s, DebugView::Normals); }
bool run_overdraw(Shell& s) { return choose(s, DebugView::Overdraw); }

bool is_off(const Shell&) { return debug_view() == DebugView::Off; }
bool is_wireframe(const Shell&) { return debug_view() == DebugView::Wireframe; }
bool is_unlit(const Shell&) { return debug_view() == DebugView::Unlit; }
bool is_normals(const Shell&) { return debug_view() == DebugView::Normals; }
bool is_overdraw(const Shell&) { return debug_view() == DebugView::Overdraw; }

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kDebugOff{{"view.debug.off", "View/Debug", "Off", "", "kind:viewport", run_off, nullptr, is_off}};
const ExtCommandRegistration kDebugWireframe{{"view.debug.wireframe", "View/Debug", "Wireframe", "", "kind:viewport",
                                              run_wireframe, unavailable, is_wireframe}};
const ExtCommandRegistration kDebugUnlit{{"view.debug.unlit", "View/Debug", "Unlit", "", "kind:viewport",
                                          run_unlit, unavailable, is_unlit}};
const ExtCommandRegistration kDebugNormals{{"view.debug.normals", "View/Debug", "Normals", "", "kind:viewport",
                                            run_normals, unavailable, is_normals}};
const ExtCommandRegistration kDebugOverdraw{{"view.debug.overdraw", "View/Debug", "Overdraw", "", "kind:viewport",
                                             run_overdraw, unavailable, is_overdraw}};

}  // namespace
}  // namespace echo::shell
