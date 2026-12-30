#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::model { struct Document; }

namespace echo::ui {

enum class QuestVerdict : u8 { None, Converted, StandIn, Dropped };
// Built once per Quest report generation (last_quest_report's), looked up per row in O(1).
QuestVerdict quest_verdict(ActorId);
bool quest_verdicts_stale(const model::Document&);   // the document changed since that report: badges read "as of last Quest check"

// PF-04: what a feature does on Quest, for the badge on its menu entry or control. Each row names the converter
// rule it rests on, so its verdict is that rule's step and cannot drift from what the Quest export does.
struct QuestFeatureBadge {
    std::string_view text_key;   // the command's ui_text key: its menu entry, palette row and mode tab share it
    std::string_view rule;       // a quest_rule_codes() code
    std::string_view plain;      // one sentence a creator reads on hover
};
const QuestFeatureBadge*           quest_feature_badge(std::string_view text_key) noexcept;
// "Same on Quest", "Changes on Quest" or "Partly left out on Quest", from the rule's step.
std::string_view                   quest_badge_verdict(const QuestFeatureBadge&) noexcept;
// View options > Quest dots. The old layout shows its dots always.
bool quest_dots_shown() noexcept;
void set_quest_dots_shown(bool) noexcept;

namespace detail {
inline bool g_quest_badges_off = false;   // mutant quest-badges-off
}  // namespace detail

}  // namespace echo::ui
