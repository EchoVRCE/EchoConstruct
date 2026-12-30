#pragma once

// The Play panel's test loop (TL-01, TL-03): the mark the last Play left, what changed since, and what to check.

#include <ui/play_job.hpp>

#include "shell.hpp"

namespace echo::shell {

// The mark of the last Play of the open map that reached the game; null before one did. Defined in agent/ops_play_loop.cpp:
// echo_agent is linked into test exes without the editor's app sources.
const ui::PlayMark* last_play_mark();
void                record_play_mark(ui::PlayMark);
u64                 play_mark_serial();   // bumped by each record_play_mark
// The changes since the mark, rebuilt only when the map, a revision, the history or the mark changes.
const ui::PlayChanges& changes_since_play(Shell&);
// "Changes since the last Play": each object row selects and frames its object; each edit row reads as the history says.
void draw_play_changes(Shell&);
// The status card's "What to check" lines; nothing when there is nothing to compare.
void draw_what_to_check(Shell&);

}  // namespace echo::shell
