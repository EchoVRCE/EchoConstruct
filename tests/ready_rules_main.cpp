// ready_rules_tests: the "Not ready yet" list of Play, Export and Check map (UX.md 8).
#include <cstdio>
#include <string>

#include <ui/ready_rules.hpp>

using namespace echo;

namespace {
int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
}  // namespace

int main(int, char**) {
    {
        const auto items = ui::ready_items({.pc = true, .quest = true, .has_scripts = true, .problems = {{.text = "x", .blocking = true}}});
        bool       pc = false, quest = false;
        for (const ui::ReadyItem& item : items) pc |= item.stops_pc, quest |= item.stops_quest;
        check(quest && !pc, "missing Quest files stop Quest only; a map problem stops nothing");
        check(ui::ready_items({.pc = true, .quest = true, .quest_files = true, .has_scripts = true}).empty(),
              "a map with a script needs nothing more for Quest than for PC");
    }
    {
        ui::ReadyFacts facts{.pc = true, .lighting = ui::ReadyLighting::Unfinished, .lighting_detail = "3 things changed since last time"};
        const auto     asked = ui::ready_items(facts);
        facts.lighting_by_itself = true;
        const auto by_itself = ui::ready_items(facts);
        check(asked.size() == 1 && asked[0].fix == ui::ReadyFix::FinishLighting && !asked[0].stops_pc && by_itself.empty(),
              "unfinished lighting is left to do with a button, and no line at all when Play and Export finish it themselves");
    }
    {
        model::SpawnShortfall missing;
        missing.per_team = {{model::SpawnTeam::Blue, 2}, {model::SpawnTeam::Orange, 1}};
        check(ui::spawns_missing_text(missing, true) == "Blue needs 2 more spawn points and orange needs 1."
                  && ui::spawns_missing_text(missing, false) == "The map needs 3 more spawn points.",
              "missing spawn points are counted by team, or together when the teams share them");
    }
    {
        const auto items = ui::ready_items({.pc = true, .problems = {{.text = "place", .fix_label = "Add", .to_place = true}, {.text = "wrong", .in_vain = true}}});
        check(items.size() == 2 && !items[0].to_place && items[0].in_vain && !items[0].stops_pc && items[1].to_place && !items[1].stops_pc
                  && items[1].fix == ui::ReadyFix::Problem,
              "what a new map still waits for comes last, keeps its button and is no problem");
        check(!ui::ready_as_it_is(items) && ui::ready_as_it_is(std::span(items).subspan(1)),
              "a map with only something left to place can be exported; one with a problem as well is not ready");
    }
    {
        // One problem found twice (by the checks and by the last export) is one line, so the counter and the list agree.
        const auto items = ui::ready_items({.pc = true, .problems = {{.text = "same"}, {.text = "same"}, {.text = "other"}}});
        check(items.size() == 2, "the same sentence is listed once");
    }
    check(ui::lighting_changes_text({.materials = true}) == "A material changed since last time"
              && ui::lighting_changes_text({.objects = 1, .materials = true}) == "1 object changed since last time"
              && ui::lighting_changes_text({.objects = 3, .lights = true, .layers = true}) == "3 objects, the lights and the layers changed since last time",
          "a changed material is told once: by the objects that wear it, or alone when none of them changed");
    return failures == 0 ? 0 : 1;
}
