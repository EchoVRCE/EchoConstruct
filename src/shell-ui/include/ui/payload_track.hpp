#pragma once
// RCOMBAT: the payload track as a user edits it. CR15NetTrackMoverCR.starttrackpoint names the first
// CR15TrackPointCR actor; each point's nexttrack names the next; the last holds all ones and the
// IsFinalDestination flag (layouts and laws: our notes, payload_track_roundtrip_main.cpp).
// Every edit is ONE command the caller submits as one undo entry; new points are copies of the level's own
// (stock) track points, never made-up rows.
#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace echo::ui {

class EditorController;

inline constexpr u64 kTrackEnd = ~0ull;
inline constexpr u32 kTrackFinalFlag = 0x10, kTrackCheckpointFlag = 0x20, kTrackMajorCheckpointFlag = 0x40;

struct TrackPoint {
    ActorId id{};
    u64     nodeid{};
    u32     flags{};          // component_flags: IsFinalDestination, IsCheckpoint, IsMajorCheckpoint
    u64     completion_event{};
    Vec3    position{};
};
struct PayloadTrack {
    ActorId                 mover{};   // the actor carrying CR15NetTrackMoverCR (the cart)
    std::vector<TrackPoint> points;    // start to end, following nexttrack
};

bool is_track_point(const model::Actor&);
bool is_track_mover(const model::Actor&);
// The track through `any`: the cart, or one of its points. Refuses TRACK.* when the level has no cart, the start
// names no track point, a point repeats (a loop), or the walk stops before a point flagged IsFinalDestination.
Result<PayloadTrack> payload_track(const model::Document&, std::optional<ActorId> any = std::nullopt);

// A copy of a plain point of the track (no checkpoint or final flag; the nearest one before `after` when there is
// one) placed at `world`, entered right after `after`. Inserting after the last point makes the copy the end: the
// end flag and the end's completion event move to it.
Result<persist::AuthoredCommand> author_insert_track_point(const model::Document&, ActorId after, Vec3 world,
                                                           std::string_view map_name);
// Every point of `world`, in order, entered after `after` as ONE command: the copies and links that many calls of
// author_insert_track_point make, each after the point before it.
Result<persist::AuthoredCommand> author_draw_track(const model::Document&, ActorId after, std::span<const Vec3> world,
                                                   std::string_view map_name, std::string_view label = "Draw track");
// Unlinks and deletes `point`. Refuses TRACK.TOO_SHORT below two points. Deleting the end makes the point before it
// the end (the end flag and completion event move to it).
Result<persist::AuthoredCommand> author_delete_track_point(const model::Document&, ActorId point);
// Moves `point` to position `to` of the track (0 = start). The end flag and completion event stay with the last
// position; checkpoint flags travel with their point.
Result<persist::AuthoredCommand> author_move_track_point(const model::Document&, ActorId point, std::size_t to);

// A track being drawn by clicking in the viewport. Nothing reaches the document before finish(); cancel() only
// forgets the clicked points.
class TrackDraw {
  public:
    bool                  active() const noexcept { return active_; }
    ActorId               after() const noexcept { return after_; }
    std::span<const Vec3> points() const noexcept { return points_; }
    void begin(ActorId after);
    void add(Vec3 world) { points_.push_back(world); }
    void cancel() noexcept;
    // Enters the clicked points as one undo entry and ends the draw; with no point clicked it only ends. A refusal
    // (TRACK.*) ends the draw too and changes nothing.
    Status finish(EditorController&, std::string_view map_name);

  private:
    bool              active_{};
    ActorId           after_{};
    std::vector<Vec3> points_;
};
// must-fail: a drawn track is submitted point by point, one undo entry each.
inline bool g_mutant_track_draw_many_undos = false;
// must-fail: a drawn point's links and move are not run on the scratch document, so the next point is authored
// against the track as it was before them.
inline bool g_mutant_track_draw_stale_scratch = false;

// Forward spawns: a spawn orb (script e5733295) sends a player who touches it to one of the landing spots its
// script names, switching spots as the cart passes checkpoints. A landing spot is a transform-only actor, moved
// like any actor; the payload kit carries both, so they land around the insert point, never at Fission's spots.
inline constexpr u64 kForwardSpawnScript = 0xe57332952e1cd478ull;
struct ForwardSpawnLanding {
    ActorId id{};
    u64     nodeid{};
    Vec3    position{};
};
struct ForwardSpawn {
    ActorId                          orb{};
    u64                              nodeid{};
    Vec3                             position{};
    std::vector<ForwardSpawnLanding> landings;
    std::vector<u64>                 missing;   // names in the orb's script that no actor of the map has
};
bool is_forward_spawn(const model::Actor&);
std::vector<ForwardSpawn> forward_spawns(const model::Document&);

}  // namespace echo::ui
