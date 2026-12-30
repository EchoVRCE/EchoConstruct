// FW-TUBES (FWR-60): installs the Launch tube section's push-path placer. The section lives in echo_editors, which
// links without app/*.cpp, so the editor hands it FW-VOLUMES's place_volume_kind here, the call the agent's
// create {volume} also makes.
#include <span>

#include <ui/controller.hpp>
#include <ui/tube_assembly.hpp>
#include <ui/volume_kinds.hpp>

#include "add_catalog.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

Status place_exit_push_path(ui::EditorController& c, std::span<const Vec3> points) {
    Shell* s = volume_shell_for(c);
    if (s == nullptr) {
        Status refused;
        refused.add(Diagnostic{Severity::Blocking, "E_UNAVAILABLE", "The editor window has not drawn yet; try again after its first frame.", {}, std::nullopt});
        return refused;
    }
    return place_volume_kind(*s, "push_path", AddPlace{}, {}, points);
}

const bool kExitPushPathPlacer = (ui::tubes::set_exit_push_path_placer(place_exit_push_path), true);

}  // namespace
}  // namespace echo::shell
