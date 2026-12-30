#pragma once

// View tools that never touch the level: rulers kept from Measure, the view from a spawn point at a player's eye
// height, and the shape of the player-size ghost. None of it is an edit: no undo entry, nothing in a save or an
// export. Every function takes the controller const, so none of it can reach the document.

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/controller.hpp>

namespace echo::ui {

struct Ruler {
    u32         id{};
    std::string name;
    Vec3        from{}, to{};
    std::string label;   // "<name>: 3.20 m (across 3.00 m, height +1.10 m)", rebuilt when the ruler changes
};

struct RulerSet {
    std::vector<Ruler> rulers;
    bool               shown{true};
    u32                next_id{1};
};

inline constexpr std::size_t kMaxRulers = 200;
inline constexpr std::size_t kMaxRulerName = 64;

// "3.20 m (across 3.00 m, height +1.10 m)": what Measure and a ruler's label say.
std::string distance_text(Vec3 a, Vec3 b);
f32         ruler_length(const Ruler&) noexcept;

// The `<project>.rulers` sidecar. A file written by a newer editor is left alone: nothing is read from it and
// nothing is written over it.
enum class RulersRead : u8 { Ok, Newer, NotRulers };
std::string           format_rulers(const RulerSet&);
RulersRead            parse_rulers(std::string_view text, RulerSet& out);
std::filesystem::path rulers_path(const std::filesystem::path& project);
// A never-saved map's rulers, beside its autosave and back.
void write_rulers_beside(const EditorController&, const std::filesystem::path& autosave);
void read_rulers_beside(const EditorController&, const std::filesystem::path& autosave);

// The open level's rulers, read from the sidecar the first time a project is seen and written back on every
// change. A level that has never been saved keeps its rulers in memory; they are written when it is first saved,
// and Save As takes them to the new project.
const RulerSet& rulers(const EditorController&);
const Ruler*    find_ruler(const EditorController&, u32 id);

struct RulerChange {
    u32         id{};      // the ruler kept or changed; 0 when refused
    std::string refusal;   // plain words; empty when the change was made
};
// An empty name becomes "Ruler <n>". Refused when the two ends are the same point, a coordinate is not a number,
// or kMaxRulers are kept already.
RulerChange keep_ruler(const EditorController&, Vec3 from, Vec3 to, std::string_view name = {});
struct RulerEdit {
    std::optional<std::string> name;
    std::optional<Vec3>        from, to;
};
RulerChange edit_ruler(const EditorController&, u32 id, const RulerEdit&);
bool        remove_ruler(const EditorController&, u32 id);
void        show_rulers(const EditorController&, bool shown);
// Why the rulers are not being saved ("" when they are): the sidecar is a newer editor's, or it could not be
// written. take_rulers_notice hands it out once per cause, for the log.
std::string_view rulers_unsaved_reason(const EditorController&);
std::string      take_rulers_notice();

// A standing player, as the ghost and the eyes view draw one. ESTIMATES, not read from the game: its data holds the
// names of such settings (data/echo_symbols.tsv) but no values the editor can read, and in a headset the eye height
// and the field of view are the wearer's and the headset's own. Every text that shows them says "about".
inline constexpr f32 kPlayerHeight = 1.8f;
inline constexpr f32 kPlayerRadius = 0.3f;
inline constexpr f32 kPlayerEyeHeight = 1.6f;
inline constexpr f32 kPlayerFovY = 1.5707964f;   // 90 degrees top to bottom

struct PlayerEyes {
    ActorId          spawn{};
    std::string_view team;   // "Blue", "Orange"...: the spawn point's team as the editor names it
    Vec3    eye{};
    f32     yaw{};   // render::FlyCamera's: 0 looks down +Z, positive turns towards +X
    f32     fovy{kPlayerFovY};
};
PlayerEyes player_eyes(ActorId spawn, const Trs& spawn_pose) noexcept;

struct PlayerEyesChoice {
    std::optional<PlayerEyes> eyes;
    std::string               refusal;   // plain words when there are no eyes
};
// The view from `chosen` when it is a spawn point; with none chosen, from the spawn point after the one visited
// last, in level order, so asking again walks through them all. `visit` false answers without counting as a visit.
PlayerEyesChoice player_eyes_at(const EditorController&, std::optional<ActorId> chosen, bool visit = true);

// The agent's view.eyes reaches the viewport through this: the viewport takes the request on its next frame.
struct PlayerEyesRequest {
    bool       leave{};   // back to the view and field of view from before
    PlayerEyes eyes;
};
void                             request_player_eyes(const PlayerEyesRequest&);
std::optional<PlayerEyesRequest> take_player_eyes_request();

struct WireSegment {
    Vec3 a{}, b{};
};
// Cuts a line to the part at least `near_distance` in front of a camera at `eye` looking along `forward` (unit).
// False when none of it is: a line with one end behind the camera still draws up to the screen's edge.
bool clip_in_front(Vec3 eye, Vec3 forward, f32 near_distance, WireSegment& line) noexcept;
inline constexpr std::size_t kGhostRingSteps = 16;
// Feet ring, head ring and eye-height ring, four uprights, two arcs over each rounded end.
inline constexpr std::size_t kGhostSegments = 3 * kGhostRingSteps + 4 + 2 * kGhostRingSteps;
// A player-size capsule standing on `feet`, +Y up.
std::array<WireSegment, kGhostSegments> player_ghost_wire(Vec3 feet) noexcept;

// w7_view_tools_tests' must-fail arms: "ruler-lost-on-reload", "newer-sidecar-read", "eyes-at-feet"; "" is off.
void set_view_tools_mutant(std::string_view arm);

}  // namespace echo::ui
