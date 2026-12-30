// LS0 stub bodies; packet DF replaces them (BAKE_LIGHTS_AUTHORING §5). ls_fold and ls_reason_code are built:
// the light solver's derived-light fit uses them (light_derive.cpp).
#include <echo/bakes/light_set_fit.hpp>

#include <cmath>

namespace echo::bakes {
namespace {
template <class T>
Result<T> not_built(const char* what) {
    return Result<T>(std::vector<Diagnostic>{
        {Severity::Blocking, "LS0.NOT_BUILT", std::string(what) + " is not built yet (packet DF)", what, {}}});
}
}  // namespace

u8 ls_fold(Vec3 p) noexcept {
    const f32 bx = std::floor(p.x / kLsBlock), bz = std::floor(p.z / kLsBlock);
    const f32 fx = p.x - bx * kLsBlock, fz = p.z - bz * kLsBlock;
    // Every face of a checkerboard block borders the other fold.
    if (fx < kLsGap || fx > kLsBlock - kLsGap || fz < kLsGap || fz > kLsBlock - kLsGap) return kLsFoldGap;
    return (static_cast<long long>(bx) + static_cast<long long>(bz)) & 1 ? kLsFoldB : kLsFoldA;
}
Vec3 ls_image(const LsSymmetry&, Vec3 point) noexcept { return point; }
Vec3 ls_image_dir(const LsSymmetry&, Vec3 direction) noexcept { return direction; }
std::string_view ls_reason_code(LsReason r) noexcept {
    switch (r) {
        case LsReason::RegionGain:       return "REGION_GAIN";
        case LsReason::Regression:       return "REGRESSION";
        case LsReason::Energy:           return "ENERGY";
        case LsReason::LawSuspect:       return "LAW_SUSPECT";
        case LsReason::EmitterSuspect:   return "EMITTER_SUSPECT";
        case LsReason::AmbientSuspect:   return "AMBIENT_SUSPECT";
        case LsReason::Plausibility:     return "PLAUSIBILITY";
        case LsReason::SymmetryUnpaired: return "SYMMETRY_UNPAIRED";
        case LsReason::Direction:        return "DIRECTION";
        case LsReason::Diffuse:          return "DIFFUSE";
        case LsReason::FoldDisagree:     return "FOLD_DISAGREE";
        case LsReason::Runaway:          return "LS.RUNAWAY";
    }
    return "?";
}

Result<LsSymmetry> detect_symmetry(std::span<const LsInstance>) { return not_built<LsSymmetry>("detect_symmetry"); }
Result<LsPlan> plan_light_set(std::span<const LsSample>, u8, const LsSymmetry&) {
    return not_built<LsPlan>("plan_light_set");
}
Result<LsSelection> select_lights(std::span<const LsSample>, u8, const LsPlan&, std::span<const LsColumn>) {
    return not_built<LsSelection>("select_lights");
}
Result<LsSelection> refine_lights(std::span<const LsSample>, u8, const LsPlan&, LsSelection, const LsRetrace&) {
    return not_built<LsSelection>("refine_lights");
}
Result<LsResult> accept_light_set(std::span<const LsSample>, u8, const LsPlan&, const LsSelection&,
                                  std::span<const LsColumn>, std::span<const LsAlternative>) {
    return not_built<LsResult>("accept_light_set");
}
Result<LsResult> agree_folds(const LsResult&, const LsResult&) { return not_built<LsResult>("agree_folds"); }

}  // namespace echo::bakes
