#include <ui/ready_rules.hpp>

#include <algorithm>
#include <cctype>
#include <iterator>

namespace echo::ui {
namespace {

std::string spawn_points(u32 count) { return std::to_string(count) + (count == 1 ? " more spawn point" : " more spawn points"); }

std::string team_needs(model::SpawnTeam team) {
    switch (team) {
        case model::SpawnTeam::Blue: return "Blue needs ";
        case model::SpawnTeam::Orange: return "Orange needs ";
        case model::SpawnTeam::Spectator: return "Spectators need ";
        default: return "The map needs ";
    }
}

std::string starts_small(std::string text) {
    if (!text.empty()) text.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(text.front())));
    return text;
}

void add_lighting(const ReadyFacts& facts, std::vector<ReadyItem>& out) {
    // Under way, or done by Play and Export themselves: nothing the user has to see to.
    if (facts.lighting == ReadyLighting::Quiet || facts.lighting == ReadyLighting::Running || facts.lighting_by_itself) return;
    const std::string text = facts.lighting == ReadyLighting::NotDone
                                 ? std::string("The lighting hasn't been done yet, so the map will look flat.")
                                 : "The lighting isn't finished: " + starts_small(facts.lighting_detail) + ".";
    out.push_back({.text = text, .fix_label = "Finish it now", .fix = ReadyFix::FinishLighting});
}

}  // namespace

std::vector<ReadyItem> ready_items(const ReadyFacts& facts) {
    std::vector<ReadyItem> out;
    if (facts.quest && !facts.quest_files) {
        out.push_back({.text = "The Quest game's files aren't on this PC, so a Quest map can't be made yet.", .fix_label = "Get them from the headset",
                       .fix = ReadyFix::QuestFiles, .stops_quest = true});
    }
    // A Quest map can go without the user's scripts, so this stops nothing. A PC map needs no tools.
    if (facts.quest && facts.has_scripts && facts.pc_tools_missing) {
        out.push_back({.text = "Scripts on Quest need the script tools, and they aren't installed yet.", .fix_label = "Install them",
                       .fix = ReadyFix::ScriptTools});
    }
    const auto add_problems = [&](bool blocking, bool to_place) {
        for (const ReadyProblem& p : facts.problems) {
            if (p.blocking != blocking || p.to_place != to_place) continue;
            if (std::ranges::any_of(out, [&](const ReadyItem& said) { return said.text == p.text; })) continue;
            out.push_back({.text = p.text, .fix_label = p.fix_label, .fix = p.fix_label.empty() ? ReadyFix::None : ReadyFix::Problem,
                           .row = p.row, .to_place = to_place, .in_vain = p.in_vain});
        }
    };
    add_problems(true, false);
    add_lighting(facts, out);
    add_problems(false, false);
    add_problems(false, true);
    return out;
}

bool ready_as_it_is(std::span<const ReadyItem> items) {
    return std::ranges::all_of(items, &ReadyItem::to_place);
}

std::string spawns_missing_text(const model::SpawnShortfall& missing, bool teams_apart) {
    if (!teams_apart) return "The map needs " + spawn_points(spawns_missing(missing)) + ".";
    std::string text;
    std::size_t left = missing.per_team.size();
    for (const auto& [team, count] : missing.per_team) {
        --left;
        if (text.empty()) text = team_needs(team) + spawn_points(count);
        else text += (left == 0 ? " and " : ", ") + starts_small(team_needs(team)) + std::to_string(count);
    }
    return text + ".";
}

u32 spawns_missing(const model::SpawnShortfall& missing) {
    u32 total = 0;
    for (const auto& [team, count] : missing.per_team) total += count;
    return total;
}

std::string lighting_changes_text(const LightingChanges& changed) {
    std::vector<std::string> what;
    if (changed.objects > 0) what.push_back(std::to_string(changed.objects) + (changed.objects == 1 ? " object" : " objects"));
    else if (changed.materials) what.push_back("A material");
    if (changed.lights) what.push_back(what.empty() ? "The lights" : "the lights");
    if (changed.layers) what.push_back(what.empty() ? "The layers" : "the layers");
    if (what.empty()) return "Some things changed since last time";
    std::string text = what.front();
    for (std::size_t i = 1; i < what.size(); ++i) text += (i + 1 == what.size() ? " and " : ", ") + what[i];
    return text + " changed since last time";
}

}  // namespace echo::ui
