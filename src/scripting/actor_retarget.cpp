// Retarget_absent_actor_refs (plan D26,
// audit F4). SEAMS-1b stub: an empty absent set is a no-op, anything else refuses until K4's fix round.
#include <echo/scripting/actor_retarget.hpp>

namespace echo::script {

Result<std::vector<RetargetedRef>> retarget_absent_actor_refs(model::Document&, std::span<const u64> absent) {
    if (absent.empty()) return Result<std::vector<RetargetedRef>>(std::vector<RetargetedRef>{});
    return Result<std::vector<RetargetedRef>>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "SCR.RETARGET.NOT_BUILT",
        "Retargeting script refs to absent actors is not built yet.", {}, {}}});
}

}  // namespace echo::script
