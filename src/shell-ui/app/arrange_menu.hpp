#pragma once
// Arrange: mirror, array, scatter, line up, spread, snap, drop, stack, replace and the Quest overrides on the
// selection. Every entry runs the assistant's own op (agent/arrange_batch.hpp) as one undo step.
#include <optional>
#include <string>
#include <vector>

#include "agent/arrange_batch.hpp"

namespace echo::shell {

struct Shell;

agent::ArrangeTargets arrange_targets(Shell&);   // the selected objects, without those whose parent is selected too
// The same without the locked ones, for a job that moves them; the last picked stays when it is only the target.
// Empty, with a word to the user, when fewer than `least` are left.
agent::ArrangeTargets movable_targets(Shell&, std::size_t least, bool keep_last = false);
void draw_arrange_menu_items(Shell&);   // the Arrange menu's rows
void draw_arrange_submenu(Shell&);      // the same rows as an "Arrange" submenu, for the selection's context menus
void draw_arrange_popups(Shell&);       // the Mirror, Array and Scatter option popups; once per frame
// Runs one ec_edit batch through the agent's executor; false and a logged reason when it refused. Empty is a no-op.
bool run_arrange_batch(Shell&, const std::string& batch_json);

// ---- For the jobs that show their copies before they make them (row_tool.cpp)

std::vector<agent::CopySource> copy_sources(Shell&);   // arrange_targets and the selected lights
// The reply of a batch. `dry_run` changes nothing and answers with the places. Why it was refused is in `refusal`.
std::optional<mcp::Json> arrange_reply(Shell&, const std::string& batch_json, bool dry_run, std::string& refusal);
// The plane between the two teams' sides, or the map's origin across Z when the map has no sides yet.
struct MirrorPlane {
    Vec3 centre{}, normal{0.f, 0.f, 1.f};
};
MirrorPlane team_mirror_plane(Shell&);
void        open_row_tool(Shell&);   // Row or grid
void        open_mirror_tool(Shell&);
void        open_scatter_tool(Shell&);

}  // namespace echo::shell
