#include <echo/document-model/gameplay.hpp>

#include "tables.hpp"

namespace echo::model::gameplay {

Plumbing read_plumbing(const Document& doc) {
    static const registry::CrLayout* camera =
        registry::cr_layout_for_type(registry::type_key_of_name("CR15NetSpectatorCameraCRWin10"));
    Plumbing out;
    if (camera == nullptr) return out;
    const CsNameHash camera_system = registry::system_key_of(*camera);
    for (const Actor& actor : doc.actors) {
        if (detail::component(actor, camera_system) != nullptr) ++out.spectator_cameras;
    }
    return out;
}

}  // namespace echo::model::gameplay
