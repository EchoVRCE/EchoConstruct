#include "select_similar.hpp"

#include <string>

#include <ui/level_layers.hpp>

#include "frame_hooks.hpp"
#include "shell.hpp"
#include "user_hidden.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {

const char* select_similar_unavailable_reason(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    if (s.controller.selection().actors().empty()) return "Select an object first. This then selects every object like it.";
    return nullptr;
}

void select_similar(Shell& s) {
    if (const char* why = select_similar_unavailable_reason(s)) {
        toast(s, LogLevel::Info, why);
        return;
    }
    std::vector<const model::Document*> other_levels;
    for (const ui::LevelLayer& layer : s.controller.session().layers()) other_levels.push_back(layer.doc.get());
    SimilarObjects found = similar_objects(s.controller.document(), s.controller.selection().actors(), other_levels);
    std::erase_if(found.own, [&s](ActorId id) { return pick_blocked(s, id) || is_hidden(s, id); });
    s.controller.select(found.own, ui::SelectMode::Replace);

    std::string message = "Selected " + std::to_string(found.own.size()) + (found.own.size() == 1 ? " object." : " similar objects.");
    if (found.in_other_levels != 0) {
        message += " " + std::to_string(found.in_other_levels) + " more are in the other loaded levels, which are read-only.";
    }
    toast(s, LogLevel::Info, message);
}

}  // namespace echo::shell
