#pragma once
// Kit insertion (FROMSCRATCH_PLAN §10.5; K3 builds it).
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <vector>

#include <echo/codecs/game_level_shapes.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

enum class KitFill : u8 { All, MissingOnly };

struct KitSkip {
    u64         nodeid{};   // the kit member or balance owner that was not inserted
    std::string code;       // KIT.ALREADY_HAS, KIT.SINGLETON, ...
    std::string sentence;   // one plain sentence for the UI
};
struct KitPlan {
    AuthoredCommand          cmd;        // ONE compound: members, requires, balance owners, scene rows, level facts
    std::vector<KitSkip>     skipped;
    std::vector<Diagnostic>  notes;
    model::KitInstance       instance;   // the instance the compound appends to LevelFacts::kits
    std::size_t              nulled_script_refs{};   // F4: script actordata rows naming an actor neither kit nor level holds
};
// What insertion reads from data/kits besides the kit itself: frames.tsv (R-K) and singletons.tsv (K1).
struct KitData {
    std::vector<kits::FrameRow> frames;
    std::vector<std::string>    singletons;   // CR type names
    std::vector<std::string>    map_settings_levels;   // the recipes' source levels (persist::level_mode)
    struct Required {
        kits::Kit              kit;
        const model::Document* source{};   // the kit's source level, for its presence by content
    };
    std::vector<Required>       required;     // the kits the added kit requires (the caller's; required_kit_at)
    // Missing only judges a member that fills a counted role by that role, not by which object it is: it enters
    // only while the level has fewer of the role than the checklist asks (counted_roles of the level and of the
    // kit's source, in the same order). Empty: by identity and source nodeid only.
    std::vector<RoleCount>      level_roles, source_roles;
    // Not read from the folder: the map0 keys of the levels the game loads with the target (GLR-2a's
    // co_loaded_shape_keys, any shape array). A copied shape never keeps or takes one (VAL.SHAPE.KEY_CLASH).
    std::unordered_set<u64>     co_loaded_shape_keys;
    // Not read from the folder: actors an earlier kit of the same add staged on a copy of the level. Missing only
    // re-links only the level's own actors; these are not on the live level the entry is re-hosted on.
    std::unordered_set<u32>     staged_actor_ids;
    // Not read from the folder: the scriptassets the map's own graphs compile to (asset -> graph name). A script
    // the map authored is the map's, not stock's, so it never makes a host clash; a kit script for its slot takes it.
    std::unordered_map<u64, std::string> authored_scripts;
};
Result<KitData> read_kit_data(const std::filesystem::path& kits_dir);
// Whether a kit of these source actors can be placed away from where they stand: every Vec3/Quat value has a
// frames.tsv row that applies there, as author_add_kit frames them (KIT.FRAME_UNKNOWN, subject the actor, if not).
Status kit_frames_known(std::span<const model::Actor* const> members, std::span<const kits::FrameRow> frames);

// The placement math and frames hook live beside frame_for (document-model/kit_place.hpp).
using kits::KitPlacement;
using kits::kit_placement;
using kits::place_point;
using kits::place_rotation;
using kits::apply_kit_frames;

// `source` is the kit's source level, imported once per session and cached by its corpus sha.
// `at` is the placement; a requires-kit is passed its parent kit instance's `at` (K-14).
// An arena kit into a combat level (or the reverse) enters under the level's mode: the kit's rules members
// are skipped (KIT.MODE_SINGLETON) and one KIT.MODE_CLASH warning lists them and the members that only work
// under the kit's mode. Refusals: KIT.MODE_CLASH (a social kit outside a social level; a clash insertion
// that model::validate rejects), KIT.REQUIRES (a required kit neither recorded nor, through
// KitData::required, present by content), KIT.ALREADY_HAS (All), KIT.FRAME_UNKNOWN, KIT.DANGLING, and
// kit_level_facts_step's KIT.FACTS.* refusals. `current_parent` is ProjectSettings::parent_level_name ("" = root).
Result<KitPlan> author_add_kit(const model::Document& target, const kits::Kit&, const model::Document& source,
                               const Trs& at, KitFill, std::string_view map_name, std::string_view current_parent,
                               const KitData&);

// The level's actor-name aliases, alias -> the nodeid it resolves to. No actor table: none.
Result<std::unordered_map<u64, u64>> held_aliases(const model::Document&);

// Where a kit stands in a level that already holds some of its content, so Missing only puts the missing pieces
// back beside the level's own: the placement carrying the kit's parentless Placed members onto the level's
// actors under their source nodeids or an earlier instance's minted names. The placement most of them agree on
// wins, so a piece the user moved does not block; KIT.CONTENT_MOVED when no clear majority agrees. With none
// held, its latest recorded instance; nullopt when neither says.
Result<std::optional<Trs>> held_content_at(const model::Document& target, const kits::Kit&, const model::Document& source);
// FW-TUBES (design 3.2): the level's actor for each member it holds, by the same reading as held_content_at (the
// source nodeid, else the latest instance's minted copy). Keyed by member nodeid.
Result<std::unordered_map<u64, ActorNameHash>> held_members(const model::Document& target, const kits::Kit&, const model::Document& source);

// Where a kit the level must already hold stands, for the kits that require it (K-14): its latest recorded
// instance's placement; else, when the level holds its content without a record (a stock level), the
// placement that content implies: present means every balance owner and member held under its source nodeid, an
// identity member by its identity, placed by held_content_at, or the kit's anchor when every such piece is
// fixed. nullopt: the level lacks it.
Result<std::optional<Trs>> required_kit_at(const model::Document& target, const kits::Kit& required, const model::Document& source);

// Spawns by id (§10.5); never renumber_copied_spawn.
struct KitSpawn { u64 source_nodeid{}; u32 team{}; u32 stock_id{}; };
struct SpawnDecision {
    enum class Action : u8 { KeepId, Renumber, Skip };
    u64         source_nodeid{};
    Action      action{Action::Skip};
    u32         id{};        // the id the placed spawn gets (KeepId, Renumber)
    std::string reason;
};
Result<std::vector<SpawnDecision>> place_kit_spawns(const model::Document& target, std::span<const KitSpawn>,
                                                    std::span<const u32> parent_provided_ids);

// K3b's step (kit_scene_rows.cpp; FS_SEAMS1.md §4.2, audit R6). K3's compound calls it exactly once and
// appends what it returns. Since SG-REBUILD the +2008 rows are derived from each actor's scene node, and every
// scene-block member enters the target with its node from kit_member_scene_node (inside the members' own
// insert, so one undo removes both), so the step authors nothing: an empty list for any kit.
struct PlacedMember { u64 source_nodeid{}; ActorId placed{}; ActorNameHash placed_nodeid{}; };
Result<std::vector<AuthoredCommand>> kit_scene_rows_step(const model::Document& source, std::span<const u64> scene_row_owners,
                                                         std::span<const PlacedMember> placed);

// K3b (kit_scene_rows.cpp; plan §4.2a, §10.5, audit F10). The keys a kit's copied shapes must not take:
// the target's actor nodeids, its actors' shape keys and every key placed so far in this plan (`taken`), and
// its stored scene graph's nodes with their stored parents (`stored_parent`; empty for a level with no stored
// scene), and the co-loaded levels' shape keys (`co_loaded`).
using StoredParents = std::unordered_map<u64, std::optional<u64>>;
struct ShapeKeyPool {
    std::unordered_set<u64>              taken;
    std::shared_ptr<const StoredParents> stored_parent = std::make_shared<const StoredParents>();   // a level's thousands: shared, never copied
    std::unordered_set<u64>              co_loaded;
};
Result<ShapeKeyPool> shape_key_pool(const model::Document& target, const std::unordered_set<u64>& co_loaded = {});
// The node a placed scene-block member carries: the source's node (names, +816 words, has_w48) with no stock
// word48 (G4 gives the target's) and the source actor's shape nodes from codecs::lift_actor_shapes, each with
// its SShapeLists row, map1 symbol, names and +872 entry, ref_pose = the source pose (G5). A shape keeps its
// key unless the pool holds it; a stored shape orphaned from `placed_nodeid` itself (its owner deleted) is the
// same shape and keeps it. Otherwise a fresh key is minted, its +872 entry renamed with it, and taken.
Result<model::SceneNode> kit_member_scene_node(const model::Document& source, const model::SceneNode& source_node,
                                               u64 source_nodeid, u64 placed_nodeid, ShapeKeyPool& pool);
// The same with the source actor's shapes already lifted (codecs::lift_shapes_of_actors, once for a whole kit).
Result<model::SceneNode> kit_member_scene_node(const model::SceneNode& source_node, codecs::LiftedShapes lifted, u64 placed_nodeid,
                                               ShapeKeyPool& pool);

// One copied shape into the pool: it keeps its key unless the pool holds it (a stored orphan of `placed_nodeid`
// excepted), else takes a fresh key, its +872 entry renamed with it. The key it ends with is taken.
Status claim_shape_key(model::SceneShape&, u64 placed_nodeid, ShapeKeyPool&);
// The zones, points and lines that copies of a level's objects take along (codecs::lift_shapes_to_copy). One per
// gesture: it reads the level's scene once, for the first object that needs it. `level` outlives it.
class CopiedShapes {
public:
    explicit CopiedShapes(const model::Document& level) : level_(level) {}
    // The object's scene node holding its shapes under their own keys, which whoever places the copy claims anew;
    // empty for an object without shapes.
    Result<std::optional<model::SceneNode>> node_of(const model::Actor&);

private:
    const model::Document&                                         level_;
    std::optional<std::unordered_map<u64, codecs::LiftedShapes>> stored_;
};
// The kit's root shapes a placed member's components name (a capture volume's zone, Kit::root_shapes) are lifted
// from the source's graph root onto the member's node, so the zone moves with the member; a re-keyed shape takes
// the member's references with it. Refuses KIT.ROOT_SHAPE for a member that names one but has no scene node.
Status carry_root_shapes(const model::Document& source, std::span<const u64> root_shapes, u64 placed_nodeid,
                         std::optional<model::SceneNode>& node, std::vector<model::ComponentInstance>& components, ShapeKeyPool& pool);

// An actor-table alias (the disc's): `alias` resolves to `target_nodeid`. One journaled edit.
Result<AuthoredCommand> author_alias(const model::Document&, u64 alias, u64 target_nodeid);

// After `kits` are in `target` (sources[i] is kits[i]'s source level): every script actor parameter that names a
// Mint member's stock nodeid, which the level lacks, is pointed at the member's minted piece. Insertion never
// sees a script outside the kit (a template's shell), and leaves a member's raw self-reference at its stock
// nodeid. ONE compound; nullopt when no parameter names such a member.
Result<std::optional<AuthoredCommand>> author_follow_minted_members(const model::Document& target, std::span<const kits::Kit> kits,
                                                                     std::span<const model::Document* const> sources);

}  // namespace echo::persist
