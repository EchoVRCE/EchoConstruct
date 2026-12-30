// W3-ERR-MODE's one-click fixes (fix_registry.hpp). The handlers are the Gamemode page's own actions
// (gamemode_view.cpp); this file only routes the fix ids to them.
#include <ui/fix_registry.hpp>
#include <ui/gamemode_view.hpp>

namespace echo::ui {
namespace {

Status give_mode_name_fix(EditorController& c, const PreflightFinding&) { return gamemode::give_mode_name(c); }
Status clamp_rule_value_fix(EditorController& c, const PreflightFinding&) { return gamemode::clamp_rule_values(c); }
Status use_stock_gametype_fix(EditorController& c, const PreflightFinding&) { return gamemode::use_stock_gametype(c); }
Status fill_team_spawns_fix(EditorController& c, const PreflightFinding&) { return gamemode::fill_team_spawns(c); }
Status set_parent_level_fix(EditorController& c, const PreflightFinding&) { return gamemode::set_spawn_parent(c); }

const FixHandlerRegistration kGiveModeName{PreflightFix::GiveModeName, give_mode_name_fix};
const FixHandlerRegistration kClampRuleValue{PreflightFix::ClampRuleValue, clamp_rule_value_fix};
// Replaces a gametype the user typed, so not safe; adding spawn points removes nothing.
const FixHandlerRegistration kUseStockGametype{PreflightFix::UseStockGametype, use_stock_gametype_fix};
const FixHandlerRegistration kFillTeamSpawns{PreflightFix::FillTeamSpawns, fill_team_spawns_fix, FixSafety::Safe};
const FixHandlerRegistration kSetParentLevel{PreflightFix::SetParentLevel, set_parent_level_fix};

// Only codes that validate_mode raises over the stored mode: a refused edit (RULES.RANGE from the controller,
// MODE.GAMETYPE from the gametype field) left nothing in the document for these fixes to change.
const KnownFixRegistration kModeName{"MODE.NAME", PreflightFix::GiveModeName, "Make the name legal"};
const KnownFixRegistration kSettingRange{"MODE.SETTING.RANGE", PreflightFix::ClampRuleValue, "Bring into range"};
const KnownFixRegistration kSubmodeUnknown{"MODE.SUBMODE.UNKNOWN", PreflightFix::GiveModeName, "Use the map's own combat mode"};
const KnownFixRegistration kMercyOrder{"RULES.MERCY_ORDER", PreflightFix::ClampRuleValue, "Raise the private mercy lead"};
const KnownFixRegistration kGametypeNovel{"MODE.GAMETYPE.NOVEL", PreflightFix::UseStockGametype, "Use the game's own kind of game"};
const KnownFixRegistration kSpawnsShort{"MODE.SPAWNS.SHORT", PreflightFix::FillTeamSpawns, "Add spawn points"};
const KnownFixRegistration kCombatParent{"VAL.COMBAT.PARENT", PreflightFix::SetParentLevel, "Give both teams spawn points"};
const KnownFixRegistration kModeParent{"VAL.MODE.COMBAT.PARENT", PreflightFix::SetParentLevel, "Give both teams spawn points"};

}  // namespace
}  // namespace echo::ui
