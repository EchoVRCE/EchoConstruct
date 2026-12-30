// LS0 stub bodies; packet DA replaces them (BAKE_LIGHTS_AUTHORING §4.6, §5.10).
#include <ui/session.hpp>

namespace echo::ui {
namespace {
Status refused(const char* what) {
    Status status;
    status.add({Severity::Blocking, "LS0.NOT_BUILT", std::string(what) + " is not built yet (packet DA)", what, {}});
    return status;
}
}  // namespace

Status EditorSession::apply_derived_light_set(const DerivedLightSet&) { return refused("apply_derived_light_set"); }
Status EditorSession::add_source_derived_lights() { return refused("add_source_derived_lights"); }
Status EditorSession::derive_light_set() { return refused("derive_light_set"); }
Status EditorSession::rederive_lights() { return refused("rederive_lights"); }
Status EditorSession::make_light_ordinary(u64) { return refused("make_light_ordinary"); }
Status EditorSession::remove_derived_lighting() { return refused("remove_derived_lighting"); }

}  // namespace echo::ui
