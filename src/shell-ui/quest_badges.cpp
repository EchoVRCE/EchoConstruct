#include <ui/quest_badges.hpp>

#include <algorithm>

#include <echo/quest/rules.hpp>

namespace echo::ui {
namespace {

constexpr std::string_view kSmallerLightMaps = "The baked lighting comes along, with its light maps capped to a smaller size.";

constexpr QuestFeatureBadge kBadges[] = {
    {"menu.file.bake", "QS.BUDGET.LIGHTMAP_CAP", kSmallerLightMaps},
    {"menu.file.bake_preview", "QS.BUDGET.LIGHTMAP_CAP", kSmallerLightMaps},
    {"command.mode_light", "QS.BUDGET.LIGHTMAP_CAP", kSmallerLightMaps},
    {"menu.file.fit_probes", "QS.F8.PROBE_TRANSCODED", "Reflections come along, stored the way the headset reads them."},
    {"menu.view.baked_only", "QS.FX.LIGHTS_REDUCED",
     "Quest reduces some real-time lights. This preview shows the map lit by its baked lights only."},
    {"command.mode_script", "QS.F4.SCRIPT_DROPPED",
     "A script the Quest game cannot run is left out of the Quest build; the Quest report names each one."},
    {"command.mode_screens", "QS.F12.CANVAS", "Screens and their buttons come along through Quest's own screen rules."},
    {"menu.gameplay.trigger_volume", "QS.F1.RETYPE", "Trigger zones come along unchanged; not yet checked on a headset."},
    {"menu.gameplay.teleport", "QS.F1.RETYPE", "Teleports come along unchanged; not yet checked on a headset."},
};

bool g_dots_shown = false;

}  // namespace

bool quest_dots_shown() noexcept { return g_dots_shown; }
void set_quest_dots_shown(bool on) noexcept { g_dots_shown = on; }

QuestVerdict quest_verdict(ActorId) { return QuestVerdict::None; }

bool quest_verdicts_stale(const model::Document&) { return false; }

const QuestFeatureBadge* quest_feature_badge(std::string_view text_key) noexcept {
    if (detail::g_quest_badges_off) return nullptr;
    const auto row = std::ranges::find(kBadges, text_key, &QuestFeatureBadge::text_key);
    return row == std::end(kBadges) ? nullptr : row;
}

std::string_view quest_badge_verdict(const QuestFeatureBadge& badge) noexcept {
    const quest::RuleCode* rule = quest::find_rule_code(badge.rule);
    if (rule == nullptr) return {};
    switch (rule->step) {
        case quest::Step::Same:      return "Same on Quest";
        case quest::Step::Converted: return "Changes on Quest";
        case quest::Step::Dropped:   return "Partly left out on Quest";
        case quest::Step::Override:  return {};
    }
    return {};
}

}  // namespace echo::ui
