#pragma once

#include <array>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <ui/views.hpp>

namespace echo::model {
struct Document;
}

namespace echo::ui {

class EditorController;

// Hide, Isolate and Lock over the controller's ActorVisibility (W3-HIDE). View state: each call that changes something
// is one undo step, but the map stays saved as it was, and nothing gets into the document or the export. Saved beside
// the project. Every change bumps ActorVisibility::generation and refreshes hidden_tree, so the viewport re-sends the
// set only then. A hidden light loses its marker and still shines; a locked one takes no click and no drag box.
void set_objects_hidden(EditorController&, std::span<const ActorId>, std::span<const LightId>, bool hidden);
void set_objects_locked(EditorController&, std::span<const ActorId>, std::span<const LightId>, bool locked);
void set_actors_hidden(EditorController&, std::span<const ActorId>, bool hidden);
void set_actors_locked(EditorController&, std::span<const ActorId>, bool locked);
// Hides every actor but `keep` and their descendants. leave_isolate brings back exactly what was hidden before.
void isolate_actors(EditorController&, std::span<const ActorId> keep);
void leave_isolate(EditorController&);
bool isolating(const EditorController&) noexcept;
// Clears Hide and Isolate, lights too; locks stay.
void show_all_actors(EditorController&);
// hidden_tree = `hidden` and their descendants, plus the isolated actors, against the document as it stands.
// Ids of deleted actors stay in `hidden` and `locked`, so an undone delete comes back hidden.
void refresh_hidden_tree(EditorController&);
u32  hidden_actor_count(const EditorController&) noexcept;
u32  locked_actor_count(const EditorController&) noexcept;

// `<project>.viewstate`: one `hidden|locked|isolated<TAB>0x<nodeid>` line per actor, keyed by nodeid because
// ActorIds change on every open, and `lighthidden|lightlocked<TAB><name>` per light. Unknown nodeids and unparsable lines are dropped.
std::filesystem::path view_state_path(const std::filesystem::path& project);
void                  write_view_state(std::ostream&, const model::Document&, const ActorVisibility&);
void                  parse_view_state(std::string_view text, const model::Document&, ActorVisibility&);
// Both do nothing for a project never saved. Saving an empty state removes the file.
bool save_view_state(const EditorController&);
void load_view_state(EditorController&);

// Edit > Select (W7-SELECT). Each answers the objects to select, in document order, with the hidden and locked ones
// left out and counted: a click cannot select those either.
inline bool g_mutant_inverse_keeps_locked = false;   // must-fail: locked objects join the selection

struct SelectOutcome {
    std::vector<ActorId> ids;
    u32                  hidden{};
    u32                  locked{};
};
SelectOutcome selectable_actors(const EditorController&, std::span<const ActorId>);
SelectOutcome inverse_selection(const EditorController&);
SelectOutcome children_of_selection(const EditorController&);   // what is directly under each selected object
SelectOutcome parents_of_selection(const EditorController&);
// "Selected 12 objects." plus, when some were left out, " Left out 3 hidden and 1 locked."
std::string select_outcome_text(const SelectOutcome&);

// Where the gizmo turns and scales a selection. View state: saved in `.viewstate` as one `pivot<TAB><key>` line,
// left out for LastSelected.
enum class PivotMode : u8 { LastSelected, Centre, EachOrigin, BottomCentre };
inline constexpr std::size_t kPivotModeCount = 4;
struct PivotModeName {
    std::string_view key;     // the `.viewstate` word and the agent's enum item
    std::string_view label;   // the menu item
};
inline constexpr std::array<PivotModeName, kPivotModeCount> kPivotModeNames{{
    {"last", "Last selected"}, {"centre", "Selection centre"}, {"each", "Each object's own origin"}, {"bottom", "Bottom centre"}}};
std::optional<PivotMode> pivot_mode_of(std::string_view key) noexcept;
PivotMode                pivot_mode(const EditorController&) noexcept;
void                     set_pivot_mode(EditorController&, PivotMode);

inline bool g_mutant_pivot_ignores_mode = false;   // must-fail: every mode turns about the last selected object
// Where the gizmo sits: `extent` is the box around what is being moved, `last` the last selected object's origin.
Vec3 pivot_point(PivotMode, Vec3 last, const Aabb& extent) noexcept;
// One dragged object's transform when the gizmo went from `handle_start` to `handle_now`: about the gizmo, or for
// EachOrigin about the object's own origin (a move still moves every object alike).
Trs pivoted_transform(PivotMode, const Trs& handle_start, const Trs& handle_now, const Trs& object_start) noexcept;

// ECHO_HIDE_MUTANT: user_hidden_tests' must-fail arms.
bool hide_mutant(std::string_view arm);

}  // namespace echo::ui
