#pragma once

#include "shell.hpp"

namespace echo::shell {

// The Hierarchy's eye and lock (ui::ActorVisibility, owned by the controller). Hiding an actor
// hides its subtree. The viewport should not pick a hidden or locked actor, and the gizmo should
// not move a locked one.
bool actor_hidden(const Shell&, ActorId);
bool actor_locked(const Shell&, ActorId);

// For the new Scene part (scene_part.cpp): a row's icon, and the read-only groups under its rows: the level's backdrop
// pieces and the levels shown with this one. A level with neither draws nothing.
const char* scene_row_icon(Shell&, u32 actor_index);
const char* light_row_icon(const model::SceneLight&);
void        draw_level_parts(Shell&, float row_height);
// The Scene panel's Sets (sets_panel.cpp): drawn under the list, beside Groups.
void draw_sets_group(Shell&);

// Re-applies the eye to the renderer after document edits. Runs every frame the viewport draws,
// whether or not the Hierarchy panel is open, so an undo cannot re-show a hidden actor.
void sync_hidden(Shell&);

// Every frame: loads the open level's family layers off the UI thread when the session asks for them
// (EditorSession::layer_request) and hands them back.
void tick_layers(Shell&);
// Loads the other levels of a map that is opening and hands them to the renderer, so the first picture has them.
void load_layers_behind_card(Shell&);
// Waits for a layer load still running: its worker reads statics that the process exit destroys.
void finish_layer_loads();

// Hands the renderer the visible layers when they or their eyes changed, or a level load dropped them.
// True when it did, so the viewport redraws.
bool sync_viewport_layers(Shell&);
// "<actor> is in <level>, read-only." for a viewport pick that hit a layer (PickHit::layer).
std::string layer_hit_text(Shell&, const render::PickHit&);

}  // namespace echo::shell
