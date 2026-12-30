#pragma once
// One row per Quest rule code that has a one-click fix (QUEST_EXPORT_DESIGN §6.3). P6 fills the table.
#include <span>
#include <string_view>

#include <ui/preflight.hpp>

namespace echo::ui {

struct QuestFix {
    std::string_view code;      // a quest_rule_codes() code
    std::string_view fix_key;   // stable; the agent's quest.fix names it
    std::string_view label;     // the button
    std::string_view hint;      // the tooltip: what the fix changes
    PreflightFix     kind;
};
std::span<const QuestFix> quest_fix_table();   // sorted by code

}  // namespace echo::ui
