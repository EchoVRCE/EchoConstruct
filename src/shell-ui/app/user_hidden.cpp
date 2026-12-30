#include "user_hidden.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>

#include <ui/view_hide.hpp>

namespace echo::shell {
namespace {

struct Sent {
    const void*           renderer{};
    u64                   generation{~0ull};
    u64                   revision{~0ull};
    u64                   document{~0ull};
    std::filesystem::path project;
};
Sent g_sent;

std::vector<ActorId> sorted_ids(const std::unordered_set<u32>& set) {
    std::vector<ActorId> ids;
    ids.reserve(set.size());
    for (u32 id : set) ids.push_back(static_cast<ActorId>(id));
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::vector<ActorId> selected(const Shell& s) {
    const std::span<const ActorId> actors = s.controller.selection().actors();
    return {actors.begin(), actors.end()};
}

std::vector<LightId> selected_lights(const Shell& s) {
    const std::span<const LightId> lights = s.controller.selection().lights();
    return {lights.begin(), lights.end()};
}

}  // namespace

void hide_selection(Shell& s) {
    if (hide_unavailable_reason(s) != nullptr) return;
    const std::vector<ActorId> ids = selected(s);
    const std::vector<LightId> lights = selected_lights(s);
    ui::set_objects_hidden(s.controller, ids, lights, true);
    s.controller.clear_selection();
}

void isolate_selection(Shell& s) {
    if (isolate_unavailable_reason(s) != nullptr) return;
    if (ui::isolating(s.controller)) ui::leave_isolate(s.controller);
    else ui::isolate_actors(s.controller, selected(s));
}

void show_all(Shell& s) {
    if (s.session().is_open()) ui::show_all_actors(s.controller);
}

void toggle_lock_selection(Shell& s) {
    if (hide_unavailable_reason(s) != nullptr) return;
    const std::vector<ActorId> ids = selected(s);
    const std::vector<LightId> lights = selected_lights(s);
    const bool every_locked = std::ranges::all_of(ids, [&](ActorId id) { return is_locked(s, id); })
                              && std::ranges::all_of(lights, [&](LightId id) { return is_locked(s, id); });
    ui::set_objects_locked(s.controller, ids, lights, !every_locked);
}

bool is_hidden(const Shell& s, ActorId id) { return s.controller.visibility().hidden_tree.contains(static_cast<u32>(id)); }
bool is_locked(const Shell& s, ActorId id) { return s.controller.visibility().locked.contains(static_cast<u32>(id)); }
bool isolating(const Shell& s) { return ui::isolating(s.controller); }
bool is_hidden(const Shell& s, LightId id) { return s.controller.visibility().hidden_lights.contains(static_cast<u32>(id)); }
bool is_locked(const Shell& s, LightId id) { return s.controller.visibility().locked_lights.contains(static_cast<u32>(id)); }
u32  hidden_count(const Shell& s) {
    return ui::hidden_actor_count(s.controller) + static_cast<u32>(s.controller.visibility().hidden_lights.size());
}

const char* hide_unavailable_reason(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    if (s.controller.selection().empty() && s.controller.selection().lights().empty()) return "Select the objects to hide first.";
    return nullptr;
}

const char* isolate_unavailable_reason(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    if (!ui::isolating(s.controller) && s.controller.selection().empty()) return "Select the objects to keep in view first.";
    return nullptr;
}

void set_hidden(Shell& s, std::span<const ActorId> ids, bool hidden) { ui::set_actors_hidden(s.controller, ids, hidden); }
void set_locked(Shell& s, std::span<const ActorId> ids, bool locked) { ui::set_actors_locked(s.controller, ids, locked); }

void tick_user_hidden(Shell& s) {
    ui::EditorController& c = s.controller;
    const bool            open = c.session().is_open();
    const u64             document = open ? c.document_generation() : 0;
    if (document != g_sent.document) {
        // A new document: the controller cleared the view state; the project's saved copy comes back.
        g_sent.document = document;
        g_sent.project = c.session().project_path();
        if (open) ui::load_view_state(c);
        g_sent.revision = ~0ull;
    } else if (c.session().project_path() != g_sent.project) {
        g_sent.project = c.session().project_path();   // Save As: the view state follows the project
        ui::save_view_state(c);
    }
    if (g_sent.revision != s.doc_revision) {
        g_sent.revision = s.doc_revision;
        ui::refresh_hidden_tree(c);
    }
    const ui::ActorVisibility& v = c.visibility();
    if (!s.renderer || (g_sent.renderer == s.renderer.get() && g_sent.generation == v.generation)) return;
    s.renderer->set_user_hidden(sorted_ids(v.hidden_tree), sorted_ids(v.locked));
    g_sent.renderer = s.renderer.get();
    g_sent.generation = v.generation;
    redraw_viewport(s);
}

}  // namespace echo::shell
