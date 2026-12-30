#pragma once

#include <span>

#include "shell.hpp"

namespace echo::shell {

// W3-HIDE's seam (WAVE3 3.2): Hide, Isolate, Show all and Lock for the menus, keys and the viewport chip, over
// ui/view_hide.hpp. Editor view state: each is an undo step, never in the export.
void hide_selection(Shell&);          // H: the selected actors stop drawing and picking; the selection clears
void isolate_selection(Shell&);       // Shift+H: everything but the selection hidden; again leaves isolate
void show_all(Shell&);                // Alt+H
void toggle_lock_selection(Shell&);   // locked: drawn, never picked in the viewport, not movable or editable
bool is_hidden(const Shell&, ActorId);
bool is_locked(const Shell&, ActorId);
bool is_hidden(const Shell&, LightId);
bool is_locked(const Shell&, LightId);
bool isolating(const Shell&);
u32  hidden_count(const Shell&);   // objects and lights
const char* hide_unavailable_reason(const Shell&);      // nullptr = available
const char* isolate_unavailable_reason(const Shell&);   // nullptr = available (leaving isolate always is)
// The Scene list's eye and lock, and its folder menus.
void set_hidden(Shell&, std::span<const ActorId>, bool hidden);
void set_locked(Shell&, std::span<const ActorId>, bool locked);
// Every frame (sync_hidden): loads the project's saved view state when a document opens, re-derives the hidden set
// after edits, and hands the renderer the hidden and locked actors when they or the renderer changed.
void tick_user_hidden(Shell&);

}  // namespace echo::shell
