#pragma once
// The import-source watcher's host side (WAVE6 4.2 S0; W6-IMPORT implements it). Stubs until then.
#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// Once per frame (C-M1). Key = ui::source_watch_key: one O(1) compare per frame. Only when the key changed (at most
// once per edit, never per frame), or after note_import_sources_changed, it compares the set of ImportSource files
// with the armed set, O(sources), and re-arms on a difference. The key covers open, close, import, reimport, undo
// and redo with no new controller accessor (N5). Then it drains changes into chips. Stub: clears the note.
void tick_source_watch(Shell&);
// For a change to an ImportSource's file that publishes no edit, so the key does not move. Its one call site is
// Locate source in the Assets panel (C-I3): the reimport queued after it publishes only when it succeeds. Stub:
// sets the note that tick_source_watch reads.
void note_import_sources_changed(Shell&);
// Bumped once per batch of file changes the watcher hands over and once per finished watcher reimport (which may
// restamp a record without an edit): a panel showing source states re-reads them only when this moves.
u64  source_changes_seen();
// The watcher is reimporting this source or has it queued, so a by-hand Reimport would only repeat it.
bool source_reimport_pending(u64 import_source);
// Files that changed or went and wait for the user's answer: Check map lists them, one row each.
bool source_changes_waiting();
void draw_source_changes(Shell&);
void draw_source_actions(Shell&, u64 import_source);  // "Edit in Blender" / "Open source file"; stub: nothing (C-I1)
void show_import_summary(Shell&, u64 import_source);  // the W5 import summary for a reimport; stub: nothing (C-I2)

}  // namespace echo::shell
