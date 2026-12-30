#pragma once
// The reverse step table (QUEST_IMPORT_DESIGN §6): the QI.* codes, checked by check_rules_table like the
// export table in rules.cpp, which stays untouched.
#include <span>

#include <echo/quest/rules.hpp>

namespace echo::quest {

std::span<const FamilyRules> quest_import_rules_table() noexcept;
std::span<const RuleCode>    quest_import_rule_codes() noexcept;
const RuleCode*              find_import_rule_code(std::string_view) noexcept;   // nullptr when not a QI code
bool                         import_family_has_code(Family, std::string_view) noexcept;

}  // namespace echo::quest
