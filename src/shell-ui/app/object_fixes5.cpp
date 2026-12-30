// W5-OBJECTS' one-click fixes (fix_registry.hpp), on the S0b ids AddCanvasReceiver and UseWholeModel.
#include <array>
#include <string>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>

namespace echo::ui {
namespace {

Status no_object(const PreflightFinding& f) {
    return Status(std::vector{Diagnostic{Severity::Blocking, "UI.FIX.NO_OBJECT",
                                         "This problem names no object to fix. Select the object and try again.", f.code, {}}});
}

// A canvas shown on a model registers with the actor's TextureOverride row; adding that row is the whole fix.
Status add_canvas_receiver(EditorController& c, const PreflightFinding& f) {
    if (f.actors.empty()) return no_object(f);
    const std::array<CsNameHash, 1> receiver{codecs::system_of_type("CTextureOverrideCRWin10")};
    return c.add_components(f.actors.front(), receiver, "Add the screen's picture receiver");
}

Status use_whole_model(EditorController& c, const PreflightFinding& f) {
    if (f.actors.empty()) return no_object(f);
    Status all;
    for (const ActorId actor : f.actors) {
        for (const Diagnostic& d : c.set_collision_shape(actor, false).diagnostics()) all.add(d);
    }
    return all;
}

// Adding a component removes nothing, so it is safe to run unasked; the collision change is the user's call.
const FixHandlerRegistration kAddCanvasReceiver{PreflightFix::AddCanvasReceiver, add_canvas_receiver, FixSafety::Safe};
const FixHandlerRegistration kUseWholeModel{PreflightFix::UseWholeModel, use_whole_model};

const KnownFixRegistration kNoReceiver{"CANVAS.NO_RECEIVER", PreflightFix::AddCanvasReceiver, "Add the picture receiver"};
const KnownFixRegistration kNotAPart{"UI.COLLISION.NOT_A_PART", PreflightFix::UseWholeModel, "Use the whole model"};

}  // namespace
}  // namespace echo::ui
