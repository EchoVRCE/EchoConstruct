#include <ui/game_hub_steps.hpp>

#include <algorithm>

namespace echo::ui::game_hub {
namespace {

namespace gm = gamemode;
namespace gp = model::gameplay;

struct Bucket {
    Step             step;
    std::string_view prefix;
};
constexpr Bucket kBuckets[] = {
    {Pick, "MODE.TEMPLATE."},       {Pick, "GM.PRESET."},          {Pick, "GM.INTENT."},
    {Basics, "MODE.GAMETYPE"},      {Basics, "MODE.SUBMODE."},
    {TeamsSpawns, "VAL.SPAWN"},     {TeamsSpawns, "MODE.SPAWN"},   {TeamsSpawns, "MODE.DATA.SPAWNS"},
    {Goals, "MODE.PART."},          {Goals, "VAL.MODE."},          {Goals, "VAL.GOAL."},
    {ScoreTime, "MODE.SETTING."},   {ScoreTime, "RULES."},         {ScoreTime, "MODE.RULES_SOURCE."},
    {FlowUi, "GM.SCOREBOARD."},     {FlowUi, "GM.DISPLAY."},       {FlowUi, "GM.SCREEN."},   {FlowUi, "GM.MENU."},
    {Logic, "MODE.GRAPH."},         {Logic, "MODE.NO_RULES_GRAPH"}, {Logic, "MODE.NET."},    {Logic, "SCR."},
};

bool g_count_off = false;

bool offer_picked(const gm::GamemodeView& v) {
    return !v.current_offer.empty() && std::ranges::any_of(v.offers, [&](const gm::ModeOffer& o) { return o.key == v.current_offer; });
}

// Every team the mode plays has a spawn. A combat map's 200 series is the pool both teams spawn from.
bool teams_spawned(const gm::GamemodeView& v, const gp::Gameplay& pieces) {
    const bool both = pieces.count(gp::Team::Blue) > 0 && pieces.count(gp::Team::Orange) > 0;
    switch (gp::mode_from_key(v.mode.family).value_or(gp::Mode::Arena)) {
        case gp::Mode::Arena: return both;
        case gp::Mode::Combat: return both || pieces.count(gp::Team::Spectator) > 0;
        case gp::Mode::Social: return pieces.count(gp::Team::Social) > 0 || pieces.count(gp::SpawnKind::Primary) > 0;
    }
    return both;
}

// Every display part shows on a screen: none of its screen args is left unset.
bool displays_placed(const gm::GamemodeView& v) {
    return std::ranges::all_of(v.parts, [](const gm::PartView& part) {
        return !part.display || std::ranges::none_of(part.args, [](const gm::PartArgView& a) { return a.kind == "screen" && a.literal.empty(); });
    });
}

bool logic_sound(const gm::GamemodeView& v) {
    if (v.graph == gm::GraphState::Stale || v.graph == gm::GraphState::Missing || v.graph == gm::GraphState::Orphan) return false;
    const bool needs_graph = v.mode.kind != model::mode::ModeKind::Stock && !v.mode.parts.empty();
    return !(needs_graph && v.graph == gm::GraphState::NotBuilt);
}

}  // namespace

Step step_of(std::string_view code) noexcept {
    for (const Bucket& b : kBuckets) {
        if (code.starts_with(b.prefix)) return b.step;
    }
    return ToCheck;
}

bool needs_fixing(const PreflightFinding& f) noexcept { return f.severity != Severity::Info; }

HubStatus hub_status(const gm::GamemodeView& v, const gp::Gameplay& pieces) {
    HubStatus h;
    for (const PreflightFinding& f : v.issues) {
        if (!needs_fixing(f)) continue;
        const Step step = step_of(f.code);
        ++h.steps[step].to_fix;
        if (g_count_off && step != ToCheck) ++h.steps[ToCheck].to_fix;
    }
    const std::array<bool, kStepCount> rule{
        offer_picked(v),
        !v.mode.family.empty() && !v.runs_as.empty(),
        teams_spawned(v, pieces),
        v.picks.empty(),
        true,
        displays_placed(v),
        logic_sound(v),
        true,
    };
    for (std::size_t i = 0; i < kStepCount; ++i) {
        StepStatus& step = h.steps[i];
        step.done = rule[i] && step.to_fix == 0;
        h.done_count += step.done ? 1 : 0;
        h.to_fix_total += step.to_fix;
    }
    return h;
}

namespace detail {
void set_count_off_mutant(bool on) noexcept { g_count_off = on; }
}  // namespace detail

}  // namespace echo::ui::game_hub
