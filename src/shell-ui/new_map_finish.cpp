#include <ui/new_map_finish.hpp>

#include <algorithm>
#include <unordered_set>
#include <vector>

#include <ui/controller.hpp>
#include <ui/map_templates.hpp>
#include <ui/scene_groups.hpp>

namespace echo::ui {
namespace {

constexpr std::string_view kTubesKit = "arena_tubes";

// The tubes stand where the match kit's own arena has them. An arena without them has never been seen to start a match.
Status add_launch_tubes(EditorController& c, const MapTemplate& from, std::vector<ActorId>& tubes) {
    const auto match = std::ranges::find(from.kits, "arena_match", &TemplateKit::key);
    if (match == from.kits.end() || std::ranges::find(from.kits, kTubesKit, &TemplateKit::key) != from.kits.end()) return {};
    std::unordered_set<u32> before;
    for (const model::Actor& a : c.document().actors) before.insert(static_cast<u32>(a.id));
    Status added = c.add_kit(kTubesKit, match->at, persist::KitFill::All);
    if (!added.ok()) return added;
    for (const model::Actor& a : c.document().actors) {
        if (!before.contains(static_cast<u32>(a.id))) tubes.push_back(a.id);
    }
    return added;
}

}  // namespace

Status finish_new_map(EditorController& c, const MapTemplate& from) {
    Status               status;
    std::vector<ActorId> tubes;
    if (from.key == "true_blank_arena") status = add_launch_tubes(c, from, tubes);
    c.clear_selection();
    start_new_map_history(c);
    // Last: a restarted history reads the folders from the map's file, and this map has none yet.
    if (!tubes.empty()) {
        const Result<std::string> folder = make_set(c, tubes, "Launch tubes");
        for (const Diagnostic& d : folder.diagnostics()) status.add(d);
    }
    return status;
}

}  // namespace echo::ui
