// render.kiosk_model (FEATURES_MASTER_DESIGN 3.3, FW-KIOSK): the viewport draws a lobby kiosk's pages on the kiosk's
// screen model instead of the pointer interface's curved strip. The renderer never reads
// ui headers, so the gate is installed here and the scene build asks it once per build.
//
// --selftest-fw-kiosk: insert one stock kiosk of the open level and look at the scene and the canvas draws.
// --kiosk-mutant <arm> plants one of scene.cpp's must-fail arms.
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <echo/renderer/scene.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>

#include "gizmo_overlay.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

bool kiosk_model_offered() { return ui::evidence::feature_offered(ui::feature_keys::kRenderKioskModel); }

const struct KioskModelGateInstall {
    KioskModelGateInstall() { render::set_kiosk_model_gate(&kiosk_model_offered); }
} kKioskModelGateInstall;

}  // namespace
}  // namespace echo::shell
