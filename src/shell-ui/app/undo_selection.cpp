#include "undo_selection.hpp"

#include <algorithm>
#include <vector>

#include "shell.hpp"

namespace echo::shell {
namespace {

struct Picked {
    std::vector<ActorId> actors;
    std::vector<LightId> lights;
};

struct Step {
    Picked before, after;
};

struct Watch {
    const model::CommandStack* stack{};
    std::size_t                depth{};   // the steps done when `now` was read
    Picked                     now;
    std::vector<Step>          steps;     // the undone ones too, for a redo
};
Watch g_watch;

void read_picked(const Shell& s) {
    const ui::Selection& picked = s.controller.selection();
    if (!std::ranges::equal(g_watch.now.actors, picked.actors())) g_watch.now.actors.assign(picked.actors().begin(), picked.actors().end());
    if (!std::ranges::equal(g_watch.now.lights, picked.lights())) g_watch.now.lights.assign(picked.lights().begin(), picked.lights().end());
}

// False when the watch starts over: nothing is known of this map's earlier steps.
bool same_map(Shell& s) {
    const model::CommandStack* stack = s.session().is_open() ? &s.session().commands() : nullptr;
    if (stack != nullptr && stack == g_watch.stack) return true;
    g_watch = {.stack = stack, .depth = stack != nullptr ? stack->undo_depth() : 0};
    g_watch.steps.resize(g_watch.depth);
    return false;
}

}  // namespace

void watch_selection(Shell& s) {
    if (!same_map(s) || g_watch.stack->undo_depth() == g_watch.depth) return read_picked(s);
    const std::size_t depth = g_watch.stack->undo_depth(), known = std::min(depth, g_watch.depth);
    const Picked      before = std::move(g_watch.now);
    g_watch.now = {};
    read_picked(s);
    g_watch.steps.resize(known);
    g_watch.steps.resize(depth, {before, g_watch.now});
    g_watch.depth = depth;
}

void bring_back_selection(Shell& s) {
    if (!same_map(s)) return;
    const std::size_t depth = g_watch.stack->undo_depth(), was = g_watch.depth;
    if (depth == was || std::max(depth, was) > g_watch.steps.size()) return;
    g_watch.depth = depth;
    Picked wanted = depth < was ? g_watch.steps[depth].before : g_watch.steps[depth - 1].after;
    const model::Document& doc = s.session().document();
    std::erase_if(wanted.actors, [&](ActorId id) { return model::find_actor(doc, id) == nullptr; });
    std::erase_if(wanted.lights, [&](LightId id) { return std::ranges::find(doc.lights, id, &model::SceneLight::id) == doc.lights.end(); });
    if (!wanted.actors.empty() || !wanted.lights.empty()) s.controller.select_box(wanted.actors, wanted.lights, ui::SelectMode::Replace);
}

}  // namespace echo::shell
