// The test mint of the solve token (LIGHTING-FIT-SHIP 4.4, layer 2). Compiled only into test targets; the
// lighting_no_autosolve scan keeps the name out of src/.
#include <ui/lighting_fit.hpp>

namespace echo::ui::testing {

ExplicitSolve explicit_solve_for_tests() { return ExplicitSolve(); }

}  // namespace echo::ui::testing
