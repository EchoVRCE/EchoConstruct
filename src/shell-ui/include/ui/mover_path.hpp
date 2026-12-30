#pragma once
// W2-PATH: an object that travels through several points. Each leg is one stock CPlatformCR row (the tube doors' row
// form, platformcomponent_path_<k>), and a generated graph of stock nodes runs them in turn: On Event, then per leg
// Enable Platform and a Delay of the leg's time plus kPathLegGuard. No spline tables, no new component or node.
#include <echo/importers/model_import.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/controller.hpp>

#include <cstddef>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {
class GraphStore;
}

namespace echo::ui {

enum class PathLoop : u8 { Once, BackAndForth, Loop };

inline constexpr std::size_t kPathMaxPoints = 16;
inline constexpr f32 kPathLegGuard   = 0.05f;   // s between legs: leg k+1 starts only after leg k's stop-at-end
inline constexpr f32 kPathMinLeg     = 0.01f;   // m; closer points are one point
inline constexpr f32 kPathMinSeconds = 0.1f;    // per leg
inline constexpr f32 kPathMaxSeconds = 600.0f;
inline constexpr f32 kPathMaxClocked = 30.0f;   // s of travel a round; the first round can wait nearly as long
inline constexpr u64 kRoundStartEvent = 0x8FEA3716C99B8122ull;   // nevt_round_start, the mover starter's default

struct PathPlan {
    std::vector<Vec3> points;    // world; points[0] is where the object rests
    std::vector<f32>  seconds;   // one per leg in travel order (Loop: the closing leg last); Back and forth returns on the same times
    PathLoop          loop = PathLoop::BackAndForth;
    u64               start_on = 0;   // the event that starts it; 0 = round start
};

// One row of a path, in travel order.
struct PathLeg {
    Symbol64 name{};
    Vec3     begin{}, end{};
    f32      seconds{};
};

Symbol64    path_leg_name(std::size_t k);              // platformcomponent_path_<k>, k from 1
std::size_t path_leg_count(const PathPlan&);           // the legs `seconds` holds: points - 1, plus 1 for Loop
// `seconds` resized to path_leg_count, a new leg timed at the plan's average speed (2 s when it has none).
void        fit_leg_times(PathPlan&);
// Points closer than kPathMinLeg to the one before (and a Loop's last point on its first) dropped with the time of
// the leg that reached them. Returns how many were dropped.
std::size_t merge_close_points(PathPlan&);
// The rows `plan` becomes; UI.PATH.TOO_FEW / TOO_MANY / SHORT_LEG / TIME / ARGS refusals.
Status      path_legs(const PathPlan&, std::vector<PathLeg>& out);
// Spare time at the end of each round, for a round of `legs` that travels `travel` seconds: a frame per leg at 72
// frames a second, since a Delay ends up to a frame late. 0 for a round that doesn't follow the match's clock: a path
// that runs once, one that travels over kPathMaxClocked, and one too short to be ever too late.
f32         path_slack(PathLoop, std::size_t legs, f32 travel);
// The driver graph: `object`'s legs run in turn from `start_event`, Back and forth and Loop repeat. A round with
// path_slack begins at a whole number of rounds on the match's clock, the first one too, so every player sees the
// object in the same place. One that would begin at most 0.5 s or a tenth of a round late goes on at once, and so do all without a match.
script::AuthoredGraph path_graph(std::span<const PathLeg>, PathLoop, ActorId object, u64 start_event);

// A prop of the game placed as part of the walls and floors. The game can't move its model, only an import's.
bool is_fixed_game_prop(const model::Document&, const model::Actor&);

// The movable copy of a fixed prop, its model read on a worker while the user goes on working.
class MovableCopy {
public:
    MovableCopy(const EditorController&, ActorId prop);
    // At most one short step on the window's thread. True once make_path_mover can place the copy without a wait.
    bool    ready(const EditorController&);
    // The prop still draws the model and the materials the copy was made from.
    bool    fits(const EditorController&) const;
    ActorId prop() const { return prop_; }
    // Waits for the model. UI.PATH.NO_COPY: why this prop can have no copy.
    const Result<importers::ImportedModel>& model();

private:
    ActorId                                         prop_{};
    std::string                                     name_;
    std::vector<u64>                                look_;   // the prop's model, then each slot's material
    std::future<Result<importers::ImportedModel>>   reading_;
    std::optional<Result<importers::ImportedModel>> model_;
    int                                             warmed_{};
};

// Make it move ▸ Path, the Movement card's path edits and the agent's mover.path: `object` gets the plan's rows and
// its driver graph as ONE undo step. Rows of an earlier path or Slide on it are replaced, its own mover graphs too
// (a path graph is edited in place). Close points are merged first (an Info UI.PATH.MERGED says so). A refusal
// anywhere leaves the level unchanged. A fixed prop of the game is first replaced by a movable copy in the same step
// (an Info UI.PATH.MOVABLE_COPY says so), `copy` when it still fits; `moved` receives the object that got the path.
Status make_path_mover(EditorController&, const script::EventRegistry&, ActorId object, PathPlan, std::string label, ActorId* moved = nullptr,
                       MovableCopy* copy = nullptr);

// Where a path's object is `seconds` after its start.
Vec3 path_position(const PathPlan&, f32 seconds);
// The Movement card's "Show it moving": the card asks, the editor moves the object in the view for one trip and
// changes nothing in the map. Asking for the object that is being shown stops it.
inline std::optional<ActorId> g_show_path_request, g_shown_path;

struct PathShape {
    PathPlan              plan;
    std::vector<Symbol64> rows;    // the leg rows, in travel order
    std::string           graph;   // the driver graph; empty: nothing runs it
};
// The path read back from the object's rows and, for Once against a repeat and the start event, its driver graph.
// nullopt: not a path mover.
std::optional<PathShape> path_shape(const model::Document&, const script::GraphStore*, std::string_view map, const model::Actor&);
bool is_path_mover(const model::Actor&);
bool is_path_leg(Symbol64 row_name);   // platformcomponent_path_1 .. _30

// Where a path point goes when its object moves from `before` to `after`: it keeps its place relative to the object's
// position and rotation. Scale is not applied, so a scaled object never stretches its path.
Vec3 follow_point(const Transform& before, const Transform& after, Vec3 point);
// Every platform row of the object (CPlatformCR or CR15PlatformCR: a tube door's open and close pair, a stock catapult's
// launch and return, an animated mover's, a path's legs) with its
// begin and end points moved by follow_point: the stock rows hold those points absolutely, so without this the game
// puts the object back where its rows say. Empty when neither the position nor the rotation changed.
std::vector<model::ComponentInstance> platform_rows_following(const model::Actor&, const Transform& before, const Transform& after);
// One set-field edit per begin or end point that differs between `a`'s rows and `moved` (rows of `a`, same layout),
// appended to `out` for the caller's one undo step. Field by field: a whole-row replace would carry stale images.
void row_point_edits(const model::Actor& a, std::span<const model::ComponentInstance> moved, std::string_view label,
                     std::vector<persist::AuthoredCommand>& out);
// Make it move from where it stands: each object's left-behind platform rows (model::platform_rows_left_behind) moved
// to start where it stands, as ONE undo step. Info UI.MOVER.ALREADY_HERE when none of them was left behind.
Status reaim_platform_rows(EditorController&, std::span<const ActorId>, std::string label);


enum class PathMutant : u8 { None, NoGuard, KeepOldGraph, DropLegs, WorldPoints, PathLegsOnly, DoorRowsOnly, NoReaim };
inline PathMutant g_path_mutant = PathMutant::None;   // must-fails of mover_path_tests and owner_fix6_tests

}  // namespace echo::ui
