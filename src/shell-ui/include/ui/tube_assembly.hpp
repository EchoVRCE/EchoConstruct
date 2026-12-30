#pragma once
// Launch tubes (FW design 3.2): which of a level's tubes-kit objects make up each tube. Membership is derived, never
// stored; only the gated edits' origin records are (2.7). `assemble` is pure; `tube_assembly` is the controller's
// cached reading, keyed on (document generation, lift readiness).
#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui { class EditorController; }
namespace echo::kits { struct Kit; struct Why; }

namespace echo::ui::tubes {

// data/objects/tube_shared.tsv. Three row kinds, tab separated:
//   kit      <kit key> <why>         a kit whose members make up tubes (design 3.2); keys are names, not ids
//   launcher <script asset> <why>   a script whose host is one tube (rule 1)
//   shared   <kit> <member> <why>   a kit member every tube's scripts name: on all tubes, moved by none (rule 0)
// A bad row is refused as TUBES.DATA.* with file:line.
struct SharedRow { std::string kit; u64 member{}; std::string why; u32 line{}; };
struct TubeData {
    std::vector<std::string> kits;
    std::vector<u64>         launchers;
    std::vector<SharedRow>   shared;
    Status                   status;
};
TubeData parse_tube_data(std::string_view text, std::string_view file);
TubeData load_tube_data(const std::filesystem::path& data_dir);
inline bool is_tube_kit(const TubeData& data, std::string_view key) noexcept { return std::ranges::find(data.kits, key) != data.kits.end(); }

// The kit "One launch tube" places. Each use is a tube of its own, so its pieces take new names every time.
inline constexpr std::string_view kOneTubeKit = "arena_tubes_single";
// The kit's members that belong to another tube: the shared rows' members with the parents and pieces they stand with.
std::unordered_set<u64> shared_pieces(const TubeData&, const kits::Kit&, const model::Document& source);
// `kit` as one more tube of `level`: newly named pieces, the level's own shared pieces, and only the stock names free there.
Result<kits::Kit> one_more_tube(const TubeData&, const kits::Kit&, const model::Document& level, const model::Document& source);
// The pieces of the tube placed with `piece`, document order; empty when it was not placed as one tube.
std::vector<ActorId> placed_tube(const model::Document&, ActorId piece);

// A kit member's role, from its kit row's `why` cell (root:launcher, root:sound-host, child-of, parent-of).
enum class Role : u8 { Launcher, SoundHost, ChildOf, ParentOf, Other };
// The same role from the parsed Why (FWR-126).
Role role_of(const kits::Why& why) noexcept;
Role role_of(std::string_view why) noexcept;

struct KitMember { ActorId actor{}; u64 member{}; Role role{Role::Other}; std::string kit; };

struct AssemblyInput {
    const model::Document&     doc;
    std::span<const KitMember> members;         // the tubes-kit members the level holds (kit_insert's reading)
    const TubeData&            data;
    // Rule 3: per hosting actor (ActorId value), the actor names its hosted scripts name by literal. Null while a
    // hosted lift is outstanding: rules 3 and 5 wait, and the whole-tube move is disabled.
    const std::unordered_map<u32, std::vector<u64>>* script_refs = nullptr;
    std::vector<std::string>   unreadable;      // hosted scripts that are not equivalent, by real name
    bool                       kit_read{true};  // false while the kit and its source level are still being read
    std::vector<std::string>   kit_problems;    // why a finished kit read holds no members, in user words
};

enum class Team : u8 { Blue, Orange };
std::string_view team_name(Team) noexcept;

struct Tube {
    ActorId              seed{};
    Team                 team{Team::Blue};
    u32                  index{};        // 1-based within its team
    std::vector<ActorId> members;        // seed first; never a shared member
    std::optional<ActorId> exit;         // the tube's exit waypoint, when one of its members owns one
    std::optional<ActorId> platform;     // the launcher platform: the first member with platform rows
    // TUBES.NOT_KIT_LAUNCHER when the seed is not kit-held (a copied launcher, FWR-68): the whole-tube move is offered
    // only where a rebuild can recognise every record holder by identity. Empty: allowed, subject to the Assembly's.
    std::string            refusal_code;
    std::string            move_refusal;
};

struct Assembly {
    std::vector<Tube>                    tubes;
    std::vector<ActorId>                 shared, unassigned;
    std::unordered_map<u32, std::string> shared_why;    // ActorId value -> the reason, in user words
    std::unordered_map<u32, std::size_t> tube_of;       // ActorId value -> index into tubes
    bool                                 lifts_in{};
    std::string                          move_refusal;  // empty: Move / Turn the whole tube is allowed
    // TUBES.KIT_UNREADABLE, TUBES.NOT_READY, TUBES.UNREADABLE or TUBES.NOT_GROUPED
    std::string                          refusal_code;
};
Assembly assemble(const AssemblyInput&);

// The tube a selected actor belongs to (a shared member: the first tube; is_shared tells them apart), or null.
const Tube* tube_for(const Assembly&, ActorId);
bool        is_shared(const Assembly&, ActorId);

// The moves a whole-tube move makes: every member whose parent is not itself a member is carried rigidly about the
// seed's position, by `turn` then `offset`. Shared members and other tubes' members are never in it.
struct WholeMove { ActorId id{}; Trs before, after; };
std::vector<WholeMove> whole_tube_moves(const model::Document&, const Assembly&, const Tube&, Vec3 offset, f32 yaw_deg);

// Thresholds for rule 4 (data, not interface: a measured mismatch tunes these).
inline constexpr f32 kNearestMaxMetres   = 8.f;
inline constexpr f32 kNearestMaxFraction = 0.5f;

// The controller's reading, cached per (document generation, edit revision, readiness). The kit, its source level and
// the hosted lifts are read on a worker; until they arrive the result says so and the move stays disabled. A finished
// kit read that holds no hosted script has nothing to lift, so the lifts are in.
const Assembly& tube_assembly(const EditorController&);
// The tube section and the launch_tube adapter's one write path, so GUI and agent cannot differ. Whole-tube move: one
// undo step holding the moves and a tubes.move_whole record on every moved member (group = the seed's nodeid).
Status move_whole_tube(EditorController&, const Tube&, Vec3 offset, f32 yaw_deg);
// One object of a tube moved alone, as a plain move (no record): the section's Move selected object when the tube cannot
// move as one (FWR-14), its exit handle drag, and the agent's tube.move_one.
Status move_one_object(EditorController&, const Tube&, ActorId, Vec3 offset, f32 yaw_deg);
// A flight point (begin or end of every launcher platform row) set in world space, with a tubes.flight_path record
// on the platform actor, as one undo step. Refused with the gate's reason while tubes.flight_path is not offered.
Status set_flight_point(EditorController&, const Tube&, bool end, Vec3 world);
// The platform rows' current begin and end points (the first travelling row), when the tube has a platform.
std::optional<std::pair<Vec3, Vec3>> flight_points(const model::Document&, const Tube&);
// A whole-tube move's yaw about world up, in degrees, read off the seed.
f32 seed_yaw_deg(const model::Document&, const Tube&);
// Real names, for user text: the actor's name, else its script's display name.
std::string member_name(const model::Document&, ActorId);
// "Add a push path from this exit" places through FW-VOLUMES's place_volume_kind("push_path", ..., points), which only
// the editor links: the inspector library links without app/*.cpp, so the editor installs the placer. Unset, the
// button is disabled with that reason.
using ExitPushPathPlacer = Status (*)(EditorController&, std::span<const Vec3> points);
void               set_exit_push_path_placer(ExitPushPathPlacer) noexcept;
ExitPushPathPlacer exit_push_path_placer() noexcept;
// The path that button lays: from the exit waypoint, 4 m along its facing. Empty when the tube has no exit.
std::vector<Vec3> exit_push_path_points(const model::Document&, const Tube&);
// Lays it through the installed placer (place_volume_kind, the same call the agent's create {volume} makes), so the
// volume, its records and its one undo step are FW-VOLUMES's. Refuses TUBES.NO_EXIT and TUBES.NO_PLACER.
Status add_exit_push_path(EditorController&, const Tube&);

namespace detail {
// Must-fail switches (tests/fw/tubes.cmake). Each removes one rule the design requires.
inline bool g_mutant_shared_nearest   = false;   // rule 0 skipped: the listed shared host falls to rule 4
inline bool g_mutant_move_before_lifts = false;  // the move enabled while a hosted lift is outstanding
inline bool g_mutant_rule3_nonmember  = false;   // rule 3 adds actors outside the tubes kits
inline bool g_mutant_shared_moved     = false;   // whole_tube_moves includes shared members
inline bool g_mutant_cross_group      = false;   // whole_tube_moves includes the next tube's members
inline bool g_mutant_push_path_off_exit = false; // the exit's push path starts at the seed, not the exit
inline bool g_mutant_two_undos        = false;   // a gated edit and its record as two undo steps
inline bool g_mutant_recogniser_launchers_only = false;   // the recognisers match the launcher hosts alone
inline bool g_mutant_recogniser_identity_only = false;    // kit nodeids and names only; none once no launcher is hosted
inline bool g_mutant_copied_seed_moves = false;           // a tube seeded by a non-kit launcher may move whole
inline bool g_mutant_scope_uncommitted = false;           // a whole-tube move or flight edit rolled back as it returns
}  // namespace detail

}  // namespace echo::ui::tubes
