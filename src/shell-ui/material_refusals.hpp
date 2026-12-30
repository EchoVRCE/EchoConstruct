#pragma once
// Refusal sentences more than one material path gives, from one source so the sites cannot drift (FWR-182).
#include <ui/controller.hpp>
#include <string>

namespace echo::ui {
// MAT.CUSTOM.OWN_MODEL (MATERIALS v2.1 §5.2): an imported model's own material stays on the parts that draw it. Names
// the material and its model, and only the paths the code accepts: a game material, or a custom material made from
// one. A copy of the material is refused by the same rule, so it is never offered. A game material's undrawn copy
// (FWR-170) gets undrawn_copy_refusal's sentence.
std::string own_model_refusal(const EditorController&, u64 material);
}  // namespace echo::ui
