// W3-ERR-IMPORT's one-click fixes (fix_registry.hpp).
#include <span>
#include <vector>

#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>

namespace echo::ui {
namespace detail {
// The must-fail arm (import_heal2_tests --import2-mutant tint-refuse): the fix answers with the old refusal.
bool g_make_tintable_refuses = false;
}  // namespace detail

namespace {

// A prop whose placement row has no colour fields gets a copy of its model and materials (Make unique), whose
// material the Material section then tints for that prop alone.
Status make_tintable(EditorController& c, const PreflightFinding& f) {
    const std::span<const ActorId> picked = f.actors.empty() ? c.selection().actors() : std::span<const ActorId>(f.actors);
    const std::vector<ActorId> props(picked.begin(), picked.end());
    if (props.empty() || detail::g_make_tintable_refuses) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "MAT.COLOUR.NO_TINT",
                                             "Select the props to give a material of their own.", {}, {}}});
    }
    return c.make_props_unique(props);
}

const FixHandlerRegistration kMakeTintable{PreflightFix::MakeTintable, make_tintable};
const KnownFixRegistration   kNoTint{"MAT.COLOUR.NO_TINT", PreflightFix::MakeTintable, "Give it a material of its own to tint"};

}  // namespace
}  // namespace echo::ui
