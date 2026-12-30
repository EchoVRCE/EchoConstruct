#pragma once
// The kit data model (FROMSCRATCH_PLAN §10.3, frozen).
// data/kits/<key>.tsv is written by tools/make_kits from stock and never edited by hand.
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::kits {

enum class Pose : u8 { Placed, Fixed };   // per MEMBER (Rev 2.3 pose ruling, D23): Placed iff the member is spatial
enum class Naming : u8 { Keep, Mint };    // Keep: stock nodeid; Mint: keys::map_scoped(map, "kit/<key>/<local>")
enum class KitMode : u8 { Arena, Combat, Social, Any };

// The role a closure root plays. K1 is the one phase-1 packet that may APPEND to this list (and to the
// token table in kit_why.cpp); nothing reorders it.
enum class Role : u8 {
    Spawn, Goal, Disc, EventZone, Launcher, CaptureVolume, Payload, TrackPoint, TrackMover, LoadoutTerminal,
    SoundHost, RulesActor, NetSettings, ScriptHost, ModeLogicHost, SwapHost, BalanceOwner, GunPool, SpectatorCamera,
};
// The closure stops at these (K-5): it records `drop <nodeid> objective-kit` instead of following them.
constexpr bool is_objective_role(Role r) noexcept {
    return r == Role::CaptureVolume || r == Role::Payload || r == Role::TrackPoint || r == Role::TrackMover;
}
// The role half of the pose rule (§10.3): a spatial role is Placed. K1 also makes a root Placed when it
// draws or carries a shape, which the role alone cannot tell.
constexpr Pose default_pose(Role r) noexcept {
    switch (r) {
        case Role::Spawn: case Role::Goal: case Role::Disc: case Role::EventZone: case Role::Launcher:
        case Role::CaptureVolume: case Role::Payload: case Role::TrackPoint: case Role::TrackMover:
        case Role::LoadoutTerminal: case Role::SoundHost:
            return Pose::Placed;
        default:
            return Pose::Fixed;
    }
}
// The member rule (Rev 2.3 POSE RULING, plan §10.3; SEAMS-1b). Every spatial member moves rigidly with the
// kit's anchor; a non-spatial host stays level-anchored. A member is spatial iff it owns a table K1's
// is_spatial_table classifies spatial or carries a WorldPoint/WorldDirection frames.tsv field. Named
// exception (audit F5): the gun pool (the GunPool root's closure) stays Fixed at its stock parking pose
// until its pool rows pass. K1F computes both inputs and replaces default_pose's use in kit_closure.cpp;
// default_pose above stays only as the role half until then.
constexpr Pose member_pose(bool spatial, bool in_gun_pool) noexcept {
    return spatial && !in_gun_pool ? Pose::Placed : Pose::Fixed;
}
std::string_view         role_token(Role) noexcept;            // "spawn", "event-zone", ... (kit_why.cpp)
std::optional<Role>      role_from_token(std::string_view) noexcept;

// Why a member is in a kit. The text forms are the ONLY values the kit grammar accepts:
//   root:<role>  ref:<from>.<field>  parent-of  child-of  script-host:<asset>  alias:<hash>
//   tail-ref:<table>+<offset>  balance-owner
// <from>, <asset>, <hash>: 16 lowercase hex digits. <field>: a registry field name (it may hold dots).
// <table>: a CR type name. <offset>: 0x + lowercase hex. parse_why of what write_why writes for w is w, and
// write_why writes back exactly every s that parse_why accepts.
enum class WhyKind : u8 { Root, Ref, ParentOf, ChildOf, ScriptHost, Alias, TailRef, BalanceOwner };
struct Why {
    WhyKind     kind{WhyKind::Root};
    Role        role{Role::Spawn};   // Root
    u64         from{};              // Ref: the referencing member's nodeid
    std::string field;               // Ref
    u64         asset{};             // ScriptHost
    u64         hash{};              // Alias
    std::string table;               // TailRef
    u32         offset{};            // TailRef
    bool operator==(const Why&) const = default;
};
Result<Why> parse_why(std::string_view);   // KIT.WHY.UNKNOWN for anything else
void        write_why(std::ostream&, const Why&);
inline std::optional<Role> root_role(const Why& w) noexcept {
    return w.kind == WhyKind::Root ? std::optional<Role>(w.role) : std::nullopt;
}

struct Member { u64 nodeid{}; Naming naming{Naming::Mint}; Pose pose{Pose::Fixed}; Why why; std::optional<std::string> identity; };
struct Script { u64 asset{}; u64 host{}; bool rekey_source{false}; };              // per ASSET per host (K-4)
struct BalanceOwner { u64 nodeid{}; Naming naming{Naming::Keep}; std::vector<u64> files; };   // K-1
struct Kit {
    std::string key, title, description, source, objective;   // objective: "" | payload | capture_point
    KitMode mode{KitMode::Any};
    std::vector<std::string> requires_kits;                    // the plan's `requires` (a C++20 keyword)
    std::optional<std::string> parent, gametype, rules_source, required_level_name;
    std::vector<BalanceOwner> balance_owners;
    std::vector<u64> scene_rows;                               // K-8: owners whose CGSceneResource prop rows travel
    std::vector<u64> root_shapes;                              // root-level scene shapes a capture volume names
    Trs anchor;                                                // centroid of the Placed roots at floor height
    std::vector<Member> members;
    std::vector<std::pair<u64, u64>> aliases;
    std::vector<Script> scripts;
    std::vector<std::pair<u64, std::string>> drops;            // `drop <nodeid> <evidence>`, incl. objective-kit stops
};
using KitInstance = model::KitInstance;   // Document data (model::LevelFacts::kits), journaled with the insertion

// The kit grammar (kit_grammar.cpp, K2). parse(write(k)) == k.
Result<Kit>              parse_kit(std::string_view);
// ER-10: the user's step for a kit or mode table the editor made that no longer reads, and for a map template that
// no longer matches the game files. Both are made on the user's PC (ui/generated_content), which remakes a damaged
// cached kit on the next start, so neither names a developer tool.
std::string_view damaged_kit_advice() noexcept;
std::string_view stale_template_advice() noexcept;
namespace detail {
inline bool g_developer_advice = false;   // ER-10's must-fail arm (kit_grammar_tests): the old tools/make_kits advice
}  // namespace detail
void                     write_kit(std::ostream&, const Kit&);
std::vector<Result<Kit>> read_kits(const std::filesystem::path& dir);

// Gun carriage (K3b, with SG-REBUILD) is not built: a placed gun pool's scene-graph links are not written, so
// its guns do not spawn. Until it lands, inserting such a kit, exporting a map that holds one and the New Map
// wizard each say so with this Warning. K3b/SG-REBUILD remove it, and the tests that require it, when they land.
bool        holds_gun_pool(const Kit&);   // any member is a gun-pool root

// data/kits/frames.tsv (R-K writes it): how placement moves a tail field. A kit member field with no row
// refuses insertion (KIT.FRAME_UNKNOWN); it never ships untransformed. FS_SEAMS1.md §4.1 (audit R5).
// Header, verbatim: field cr_type offset kind frame condition kits evidence_level evidence.
// `field`, `offset`, `kind` and `kits` are R-K's labels, kept verbatim (a label may name several fields,
// e.g. "centerx/y/z"); frame_for is the ONE place that matches a label to a registry field.
enum class FieldFrame : u8 {
    Local,            // "local": placement leaves the value as stored
    WorldPoint,       // "world_point": p' = place(p)
    WorldDirection,   // "world_direction": v' = R_place v; on a Quat, q' = R_place q
    Pose,             // condition "POSE: ...": the placement op writes it (at * anchor^-1 * source_world)
    Unknown,          // "KIT.FRAME_UNKNOWN": a member carrying a value under this row refuses insertion
};
enum class FrameCondition : u8 {
    Always,             // empty condition
    FlagsMaskZero,      // "component_flags & 0x<mask> == 0"
    FlagsMaskNonZero,   // "component_flags & 0x<mask> != 0"
    OwnerHasNoParent,   // "owner has no CTransform parentxf" [" (<evidence>)"]
    NonEmpty,           // "only if non-empty": an empty array carries nothing, so the row cannot refuse it
    YawOnlyExact,       // "exact for yaw-only placement": a placement with pitch or roll refuses (KIT.FRAME_UNKNOWN)
};
// "as <name>" copies the condition of the one earlier row of the same cr_type whose label is <name> or
// ends in ".<name>" ("as beginpoint" names update.beginpoint).
struct FrameRow {
    std::string    field, cr_type, offset, kind;   // label columns, verbatim
    FieldFrame     frame{FieldFrame::Local};
    FrameCondition condition{FrameCondition::Always};
    u32            flags_mask{};                   // FlagsMaskZero / FlagsMaskNonZero
    std::string    condition_text;                 // the column as written (for messages)
    std::string    kits, evidence_level, evidence;
    bool operator==(const FrameRow&) const = default;
};
// Complete (SEAMS-1, kit_frames.cpp). KIT.FRAMES.PARSE with the line number for a wrong header, a row
// without 9 columns, or a frame word or condition outside the grammar above: no reader guesses.
Result<std::vector<FrameRow>> parse_frames(std::string_view tsv);
// What frame_for needs from the member and the placement to evaluate a condition.
// host_at_identity: the owner has no parent and sits at the identity pose both in the source and once placed.
struct FrameContext {
    u32 component_flags{}; bool owner_has_parent{}; bool array_empty{}; bool yaw_only_placement{true}; bool host_at_identity{};
};
// K3 (kit_frames.cpp; KT calls it and never re-reads the file): the frame one registry field of one CR
// type takes. KIT.FRAME_UNKNOWN when no row applies, the applying row is Unknown, or a YawOnlyExact row
// meets a placement with pitch or roll. An Unknown row at an identity host is Local: a host-local and a world
// reading then name the same bytes, which stay as they are (R_K_FRAMES.md, CR15NetSpectatorCamera).
Result<FieldFrame> frame_for(std::span<const FrameRow>, std::string_view cr_type, std::string_view field,
                             const FrameContext&);

// data/kits/singletons.tsv (K1 derives it; kit_why.cpp): CR type names with <= 1 row in every stock level.
Result<std::vector<std::string>> parse_singletons(std::string_view tsv);

}  // namespace echo::kits
