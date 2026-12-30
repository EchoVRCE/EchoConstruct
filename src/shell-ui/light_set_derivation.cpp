// LS0 stub bodies; packet DG replaces them (BAKE_LIGHTS_AUTHORING §5.9).
#include <ui/light_set_derivation.hpp>

namespace echo::ui {
namespace {
template <class T>
Result<T> not_built(const char* what) {
    return Result<T>(std::vector<Diagnostic>{
        {Severity::Blocking, "LS0.NOT_BUILT", std::string(what) + " is not built yet (packet DG)", what, {}}});
}
}  // namespace

std::vector<EmitterEntry> emitter_catalogue(const LightFitLevel&) { return {}; }

Result<std::vector<bakes::LsColumn>> bake_fit_lights(render::bake::DxrBaker&, LightFitLevel&,
                                                     std::span<const bakes::BakeLight>, u32, u32, FitProgress*) {
    return not_built<std::vector<bakes::LsColumn>>("bake_fit_lights");
}

Result<DerivedLightSet> derive_light_set(render::bake::DxrBaker&, LightFitLevel&, const LevelFit&, FitProgress*) {
    return not_built<DerivedLightSet>("derive_light_set");
}

}  // namespace echo::ui
