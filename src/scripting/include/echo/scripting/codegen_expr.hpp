#pragma once
// The operator vocabulary's identity for helper row keys (HELPER_CLASS_DESIGN 4.1, 4.2).

#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// An operator's result char, operand letters and C++ form, then the source of every xf_ / xs_ helper the
// form calls, so a changed helper changes every row key that uses it. Defined next to kOperators (H1).
std::string operator_key_text(std::string_view op);

// The execution check's row mutant of one step ("op a b ..."): the first other operation with the same result
// char and operand letters; when none has them, the step with two same-typed operands that read different
// values swapped. Empty when neither applies or `step` names no operation.
std::string mutated_step(std::string_view step);

}  // namespace echo::script
