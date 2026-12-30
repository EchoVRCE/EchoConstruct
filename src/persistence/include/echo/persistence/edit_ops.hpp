#pragma once

// E1: add, delete, duplicate, reparent and compound, authored as journaled commands. The shell's
// EditOps call these with the live Document; every command they return edits that same Document.
//
// What each one keeps true, so the export neither refuses nor loads wrong:
//   * the actor-table slots and every system's CR row slots stay the dense range [0, n)
//     (ASM.ACTOR.SLOT, FMT.CR.SLOT);
//   * a delete takes the actor's subtree with it and repairs what named the deleted actors:
//     Sym fields holding their nodeid become unset, and actor-table aliases to them are dropped;
//   * a copy gets a fresh nodeid and name and sits in the slot after its source, so no component
//     system gains a live-actor run (L-11); an added actor sits after the last actor with the same
//     component systems for the same reason.

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/commands.hpp>
#include <echo/persistence/project.hpp>

namespace echo::codecs {
struct StaticInstanceResource;
}

namespace echo::persist {

// A Content-palette entry as E1 consumes it: one actor copied out of any level's Document.
struct ActorTemplate {
    std::string                           name;       // a base for the placed actor's name
    ActorNameHash                         source{};   // the actor it was copied from
    bool                                  from_this_level{};   // a paste: `source` is in the target level
    std::vector<model::ComponentInstance> components;
    // Level resources the placed actor needs that the target may lack (a prop from another level:
    // its static-instance model row). Called with the actor exactly as it will enter; the patches
    // ride the same command, so one undo takes the actor and its resources out together.
    std::function<Result<std::vector<model::BodyPatch>>(const model::Document&, const model::ActorImage&)> closure;
    // The source level's table states for the CR systems `components` use. Placed into a level with
    // no table for one of them, the command creates it from here and declares it in the level's
    // component space.
    std::vector<model::Resource> table_states;
    // appended (W2-F5): the source's scene node with the shapes it owns (a volume's zone), world space at its
    // ref_pose. author_add gives the placed actor this node with any shape key the target holds re-minted.
    std::optional<model::SceneNode>       scene_node;
    // The source actor's world pose. author_add carries the copy's moving-platform rows from it to where the copy
    // is placed, as a move does, so a copy never runs its path from the source's place. Unset: rows are kept as is.
    std::optional<Trs>                    source_pose;
};

Result<ActorTemplate> template_from_actor(const model::Document& source, ActorId);

// Must-fail lever for split_tests (DS): a copy is made without its own static-instance and lightmap rows.
// Production never clears it.
void set_copies_get_own_rows(bool) noexcept;

// A table no donor carries, found in any stock level that ships it (the shell installs the Content index's
// lookup). A placing command then copies it in with an Info, the way a donor's table comes along; only a table
// no level has refuses E1.ADD.SYSTEM_NOT_IN_LEVEL. Unset (tests, the MCP without a corpus): donors only.
struct StockTableState {
    model::Resource state;
    std::string     level;   // the stock level it was copied from
};
using StockTableLookup = std::function<std::optional<StockTableState>(std::string_view type_name)>;
void set_stock_table_lookup(StockTableLookup);

namespace testing {
// Every table-writing op through today's whole-table producers: the reference path of the s10.2 oracle.
void use_legacy_producers(bool on) noexcept;
// Why the last native chain ran today's producers instead ("" when none has since the previous call).
std::string take_last_fallback();
}  // namespace testing

// `map_name` is the project's level name. New names are keys::map_scoped(map_name, local) when it
// is set, so actors placed by two maps from one template never share a nodeid.
// An authored actor's name as people read it: "<map>/lobby_b2_prop_3_(2)" -> "lobby b2 prop 3 (2)".
std::string readable_actor_name(std::string_view name);
// A copy of an object with no name is stored as "actor_<its source's nodeid>" (map- or kit-scoped, "_(<n>)" from the
// second on), a name nobody wrote: the source's nodeid, when the name is that form.
std::optional<u64> copied_nodeid(std::string_view name);

Result<AuthoredCommand> author_add(const model::Document&, const ActorTemplate&, const Trs& at,
                                   std::string_view map_name);
// The same, its undo step called `step`.
Result<AuthoredCommand> author_add(const model::Document&, const ActorTemplate&, const Trs& at,
                                   std::string_view map_name, std::string step);
// Why the game mode holds an actor, for Delete and the Inspector; nullopt for an ordinary actor.
// A REQUIRED host is one a stock level ships (a goal, or a disc with its flag row) or one the arena
// wiring finds by name or alias (game_frisbee, blue_goal, orange_goal). Delete takes those like any actor; the
// validator then names what the mode lacks and offers to restore it from the mode's kit. A copy
// made by Duplicate or placed from the Content panel is an extra: the wiring never resolves it, so
// it deletes like any actor, before and after an export round trip.
struct HostStatus {
    bool required{};
    bool wired{};   // the arena wiring finds it by name or alias: the game disc, a named goal
    bool disc{};    // carries the disc stack (CR15FrisbeeCR or CR15FlagCR)
};
std::optional<HostStatus> gameplay_host_status(const model::Document&, const model::Actor&);
// The nodeids the arena wiring resolves by name or alias. A goal or disc outside this set (a copy whose
// source was deleted) is never found: the game crashes at the round start looking for it.
std::unordered_set<u64> named_gameplay_hosts(const model::Document&);
// The nodeid of the actor the level gives a second name, which the game's scripts use: game_frisbee is arena_a's disc.
std::optional<u64> actor_of_alias(const model::Document&, u64 alias);
// The nodeids of every actor with a goal or disc row in the stock levels.
std::span<const u64> stock_gameplay_hosts();

Result<AuthoredCommand> author_delete(const model::Document&, std::span<const ActorId>);
// A stock level opened without some of its actors (A template's `omit` lines, the pieces its
// kits supply). Only EditorSession::open_stock_level applies it, before the history starts, so it removes
// actors from a level being opened and never from a map; Delete's guards do not apply because nothing is
// being deleted from a map. Refuses E1.OMIT.STALE when a nodeid is not in the level.
Result<AuthoredCommand> author_stock_omission(const model::Document&, std::span<const u64> nodeids);
// `readable_name` names a copy of an actor with no name of its own (the Hierarchy's recovered
// label), so the copy is not named by its source's nodeid. An unnamed part with no label either
// is named after its nearest copied ancestor ("<ancestor>_part").
Result<AuthoredCommand> author_duplicate(const model::Document&, std::span<const ActorId>,
                                         std::string_view map_name,
                                         const std::function<std::string(const model::Actor&)>& readable_name = {},
                                         const std::function<std::string(const model::Actor&)>& noun = {});
// The actors author_duplicate copies for `ids`, children included, in the order it adds their copies.
Result<std::vector<ActorId>> duplicated_actors(const model::Document&, std::span<const ActorId> ids);
// A split's piece (MATERIALS_SPLITTER §6.10): a new actor named `name` at the source's pose, parent and
// visibility. It carries the source's static-instance row with its asset set to `piece_asset`, and the rows the
// static-prop stack needs (transform, culling, level bounds, its actor row), each in the next free slot of its
// table. Its scene node, when the source has one, keeps the source's names and +816 words, with no shapes and
// no stock word48 (G4 appends one); it has no scene rows. The source is unchanged.
Result<AuthoredCommand> author_split_piece(const model::Document&, ActorId source, std::string name, u64 piece_asset,
                                          const std::string& label);
// A subtree placed one actor at a time (a Content panel object with parts, a paste): each copy
// and the template it was placed from.
struct PlacedCopy {
    ActorId              copy{};
    const ActorTemplate* from{};
};

// What placing a copy needs to know about the level its template came from: which 64-bit values
// name one of its actors, and which game-mode part (model::gameplay_identity) each actor is.
struct SourceLevel {
    std::string                                         level;
    std::unordered_map<u64, std::optional<std::string>> actors;           // nodeid -> identity
    std::unordered_set<u64>                             resource_names;   // assets and tables it holds
};
SourceLevel source_level(const model::Document&, std::string level);

// The first field id with a seat on disk; lower ids are synthetic or editor-only (registry.hpp).
inline constexpr u32 kFirstStoredField = 16;
enum class SourceRef : u8 {
    None,           // not a nodeid of the source level
    Actor,          // an actor reference
    ResourceName,   // equals an actor's nodeid AND a resource's name, in an untyped slot: not a reference
};
// How a template's 64-bit field (Symbol64 or U64, any stored field, script parameters included)
// relates to the source level's actors. The rule: the value is an actor's nodeid, and the field is
// a typed reference slot or the value is no resource's name.
SourceRef classify_source_value(const SourceLevel&, const model::ComponentInstance&, FieldId,
                                const model::FieldValue&);

// A copy's reference to an object outside the copied set that the level does not have.
struct DanglingReference {
    ActorId    copy{};
    CsNameHash system{};
    Symbol64   instance{};
    FieldId    field{};
    u64        target{};
};
struct CopyLinks {
    std::vector<AuthoredCommand>   edits;      // one field edit per changed field
    std::vector<DanglingReference> dangling;
};
// Points each copy's actor references (classify_source_value) where they belong in this level:
//   * a member of the copied set -> that member's copy (the placed disc names its own new child);
//   * another source actor with a game-mode identity this level holds exactly once -> that actor
//     (the disc's script names this level's blue and orange goals);
//   * an actor this level has under the same nodeid -> kept;
//   * otherwise it is dangling, and left as it was for the caller to report.
Result<CopyLinks> author_link_copies(const model::Document&, std::span<const PlacedCopy>, const SourceLevel&);
// `parent` ActorId{0} moves the actors to the root. World transforms do not change (A13).
Result<AuthoredCommand> author_reparent(const model::Document&, std::span<const ActorId>,
                                        ActorId parent);
// Grabbable on or off for one networked physics object, as ONE undo entry. Off removes every grab
// row (model::physics::is_grab_system), and a table that loses its last row goes with its
// declaration; the rows and those tables are kept on the actor's actor-table row
// (registry::kFieldParkedGrab). On puts the kept rows back at their slots and the tables back where
// they were declared, so off then on leaves the object exactly as it was. An object with no kept
// rows takes the grab rows it lacks from `donor`, re-keyed to the actor, a table the level lacks
// coming from the donor's state; `donor` may be null only when rows are kept. The actor and its
// subtree leave and re-enter under the same ids with the rows changed, so undo is exact.
Result<AuthoredCommand> author_set_grabbable(const model::Document&, ActorId, bool on, const ActorTemplate* donor);
// `donor`'s rows of `systems` that the actor lacks, added to it as ONE undo entry: re-keyed to the actor, at the
// end of each system's rows, a table the level lacks coming from the donor's state. The actor and its subtree
// leave and re-enter under the same ids. E1.EDIT.EMPTY when the actor already has every such row.
// The tables and component-space keys that earlier parts of ONE compound create. Every table and space patch
// sets the whole body and is written against the level before the compound, so a later part given this
// treats those tables as present and declares those keys again beside its own; it adds what it creates.
struct CompoundTables {
    std::vector<u64> created;    // systems whose table an earlier part creates
    std::vector<u64> declared;   // component-space keys an earlier part declares
};
Result<AuthoredCommand> author_add_rows(const model::Document&, ActorId, const ActorTemplate& donor,
                                        std::span<const CsNameHash> systems, const std::string& label,
                                        CompoundTables* earlier_parts = nullptr);
// Every component of `donor` added to the actor beside the rows it already has of the same system (a second
// script on a host), as ONE undo entry. E1.EDIT.ROW_HELD when the actor holds a row of that system under the
// same instance name.
Result<AuthoredCommand> author_graft_rows(const model::Document&, ActorId, const ActorTemplate& donor, const std::string& label,
                                          CompoundTables* earlier_parts = nullptr);
// Whether Grabbable off kept the actor's grab rows, so Grabbable on needs no donor.
bool has_parked_grab_rows(const model::Actor&);
// One component of the actor replaced by `after` (matched by system and instance name), as ONE undo entry: a
// change of shape, such as a script override row added to a nested table, that field edits cannot undo. The
// actor and its subtree leave and re-enter under the same ids, so undo is exact.
Result<AuthoredCommand> author_replace_component(const model::Document&, ActorId, model::ComponentInstance after,
                                                 const std::string& label);
// The rows of `system` on many objects renamed as ONE undo entry: each 64-bit value and the instance name of a row that
// is a key of its object's map becomes the mapped one. `renamed` is keyed by object id.
Result<AuthoredCommand> author_rename_rows(const model::Document&, CsNameHash system,
                                           const std::unordered_map<u32, std::unordered_map<u64, u64>>& renamed, const std::string& label);
// The static prop's CStaticInstanceModelCR row `instance` drawing `next_model`, in one undo step. Its stored
// static-instance row keeps its slot and is recorded as built for the old model, so the export, the bake and the
// visibility treat the prop as rowless: lit from another placed prop of the new model or charted by the next bake, its
// stock visibility bits opened. Its donor charts and carry recipe go and its stock collision is released. Its
// CLevelAABBCR / CBoundingSphereCR records are cleared to stock's zeros, since the game computes them from the model
// (codecs::bounds_after_model_swap). Refused when the level's table has no asset row for `next_model`
// (UI.MODEL.NO_ASSET_ROW), and when it has one but no other placed prop of the stock model keeps a row the export could
// light the prop from (UI.MODEL.NO_PLACED_ROW: every stock one was deleted).
Result<AuthoredCommand> author_swap_static_model(const model::Document&, ActorId, Symbol64 instance, u64 next_model,
                                                 const std::string& label);
// author_swap_static_model for either refusal above: `rows_from`, a stock template of the model, writes the model's
// asset and shaderset rows when the table lacks them and rebuilds the prop's stored row for the model in place, lit as a
// placed copy is. That row is recorded as built for `next_model`, so the prop exports from a row of its own and no other
// prop of the model is placed. Any other swap goes as author_swap_static_model does.
Result<AuthoredCommand> author_swap_static_model_with_rows(const model::Document&, ActorId, Symbol64 instance, u64 next_model,
                                                           const ActorTemplate& rows_from, const std::string& label);
// True when a placed prop other than `except` (a nodeid) draws `model` and has a row the export takes its static-instance
// row from (codecs::lightmap_row_sources). With none, a prop of the model exports only after a bake (PLC.SI.NEW_MODEL).
bool model_has_row_source(const model::Document&, const codecs::StaticInstanceResource& table, u64 model, u64 except);
// The name a new row of `system` takes when the game names that type by type, not by owner: the stock name
// (model::stock_component_name: ncaPhysics, ncaSound, ncaEvent) even on a blank map, else the one name most of the level's
// rows share. nullopt when the rows are named per owner, or when fewer than two rows (and not most of them) share
// one name.
std::optional<Symbol64> shared_component_name(const model::Document&, CsNameHash system);
// Test hook: shared_component_name finds none, so an add names its row by owner (the pre-0.1.18 bug).
void name_components_by_owner_for_test(bool) noexcept;
// True when Add Component of `system` would refuse COMPONENT.ADD.DUPLICATE: the actor already holds that system
// under the name an add would give it. Add Component greys these entries out, so the refusal is not reachable from it.
bool add_component_duplicates(const model::Document&, const model::Actor&, CsNameHash system);
// Test hook: add_component_duplicates always answers false (Add Component offers what the object already has).
void offer_present_components_for_test(bool) noexcept;
// Test hook: Duplicate refuses a protected spawn (E1.DUPLICATE.PROTECTED_SPAWN) instead of copying it as a team spawn.
void refuse_protected_duplicate_for_test(bool) noexcept;
// A component of `init.system` added to the actor at the end of that system's rows, as ONE undo entry. Fields
// `init` leaves out take the layout's defaults; instance name 0 means the system's shared_component_name, else
// the actor's nodeid (unique per actor and system). A level without the system's table gets an empty one, declared in its component space; when this build
// cannot make one (no layout or no component-space key) the add refuses COMPONENT.NO_TABLE naming the system.
Result<AuthoredCommand> author_add_component(const model::Document&, ActorId, model::ComponentInstance init,
                                             const std::string& label);
// The actor's (system, instance) component removed as ONE undo entry. Refuses the actor's own actor-table row
// (COMPONENT.REMOVE.REQUIRED) and a component whose instance name another component's field holds
// (COMPONENT.REMOVE.REFERENCED, naming the referrers).
Result<AuthoredCommand> author_remove_component(const model::Document&, ActorId, CsNameHash system, Symbol64 instance,
                                                const std::string& label);
// Both of them for any number of the actor's rows, as ONE undo entry and one step for the Document: the (system,
// instance) pairs leave first, in order; each written row then replaces the actor's row of its name (keeping its slot)
// or is added with the name it carries.
Result<AuthoredCommand> author_change_components(const model::Document&, ActorId, std::span<const std::pair<CsNameHash, Symbol64>> removed,
                                                 std::vector<model::ComponentInstance> written, const std::string& label);
// Test seam: `system`'s table counts as one this build cannot create; `generic_code` plants the NO_TABLE must-fail.
void deny_table_creation_for_test(CsNameHash system, bool generic_code) noexcept;
// A kit's actors (persist::author_add_kit) entered as ONE command. Each keeps the name, nodeid, parent
// and world transform it is given; its references are the caller's to set. The actors and their rows go
// after everything the level holds, in the order given; a table the level lacks comes from `table_states`.
// `aliases` (alias, target nodeid) join the actor table in the same command; an alias the level already
// resolves to the same target is kept, one resolving elsewhere refuses (E1.ALIAS.TAKEN).
struct KitActor {
    std::string                           name;
    ActorNameHash                         nodeid{};
    std::optional<ActorNameHash>          parent;
    Trs                                   transform;
    std::vector<model::ComponentInstance> components;
    // A scene-block member's type-0 node, transplanted (G7): its source's words, no stock word48, no shapes.
    std::optional<model::SceneNode>       scene_node;
};
Result<AuthoredCommand> author_insert_kit_actors(const model::Document&, std::vector<KitActor>,
                                                 std::span<const model::Resource> table_states, const std::string& label,
                                                 std::span<const std::pair<u64, u64>> aliases = {},
                                                 CompoundTables* earlier_parts = nullptr);
// One gesture's commands as ONE undo entry.
Result<AuthoredCommand> author_compound(std::vector<AuthoredCommand>, std::string label);

// L-11: per component system, the blocks of consecutive rows whose owning actor is live. The
// engine's run table holds about 32; a level that exceeds it faults on load without a message.
struct SystemRuns {
    CsNameHash  system{};
    std::size_t runs{};
};
std::vector<SystemRuns> component_runs(const model::Document&);

}  // namespace echo::persist
