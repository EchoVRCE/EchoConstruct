// rules_gaps.hpp in the one list of problems (Check map, Play and Export), each with its repair.
#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/fix_registry.hpp>
#include <ui/rules_gaps.hpp>

namespace echo::shell { const ui::EditorController* producer_controller(); }   // producer_context.cpp

namespace echo::ui {
namespace {

constexpr std::array<std::pair<RulesGapKind, std::string_view>, 7> kCodes{{
    {RulesGapKind::CaptureLocked, "MAP.RULES.CAPTURE_LOCKED"},
    {RulesGapKind::PayloadStopped, "MAP.RULES.PAYLOAD_STOPPED"},
    {RulesGapKind::DiscCantScore, "MAP.RULES.DISC_CANT_SCORE"},
    {RulesGapKind::GoalShuts, "MAP.RULES.GOAL_SHUTS"},
    {RulesGapKind::SpawnNumbers, "MAP.RULES.SPAWN_NUMBERS"},
    {RulesGapKind::NobodyReady, "MAP.RULES.NOBODY_READY"},
    {RulesGapKind::NobodyGoesHome, "MAP.RULES.NOBODY_GOES_HOME"},
}};

struct Asked {
    ContentStamp content;   // a move leaves it as it is, and no answer here reads a place
    u64          graphs{};
    std::string  map_name;
    bool         private_combat{};
    bool         operator==(const Asked&) const = default;
};

std::vector<RulesGap> gaps_of(const ProducerInput& in) {
    const EditorController* c = shell::producer_controller();
    const bool              open_map = c != nullptr && &c->document() == &in.doc;
    const bool              private_combat = open_map && std::ranges::any_of(c->session().mode_spec().gametypes, [](const std::string& g) { return g.starts_with("echo_combat_private"); });
    const auto              look = [&] { return rules_gaps(in.doc, in.context.graphs, in.sources.map_name, in.context.events, private_combat); };
    if (!open_map) return look();
    static std::optional<Asked>  asked;
    static std::vector<RulesGap> answer;
    Asked now{c->content_stamp(), in.context.graphs != nullptr ? in.context.graphs->revision() : 0, std::string(in.sources.map_name), private_combat};
    if (asked != now) {
        answer = look();
        asked = std::move(now);
    }
    return answer;
}

void produce(const ProducerInput& in, std::vector<PreflightFinding>& add) {
    for (RulesGap& gap : gaps_of(in)) {
        PreflightFinding& f = add.emplace_back();
        f.severity = Severity::Warning;
        f.code = std::ranges::find(kCodes, gap.kind, &std::pair<RulesGapKind, std::string_view>::first)->second;
        f.message = std::move(gap.message);
        f.hint = std::move(gap.hint);
        f.actors = std::move(gap.actors);
        f.fix = gap.fix_label.empty() ? PreflightFix::SelectAndFrame : PreflightFix::RepairRulesGap;
        f.fix_label = gap.fix_label.empty() ? "Show" : std::move(gap.fix_label);
        f.go_to = "Select";
    }
}

Status repair(EditorController& c, const PreflightFinding& f) {
    const auto row = std::ranges::find(kCodes, std::string_view(f.code), &std::pair<RulesGapKind, std::string_view>::second);
    if (row == kCodes.end()) return Status(std::vector{Diagnostic{Severity::Blocking, "UI.RULES_GAP", "This problem has no repair here.", f.code, {}}});
    return repair_rules_gap(c, row->first, f.actors);
}

const FindingProducerRegistration kProducer{"rules-gaps", produce};
const FixHandlerRegistration      kRepair{PreflightFix::RepairRulesGap, repair};

}  // namespace
}  // namespace echo::ui
