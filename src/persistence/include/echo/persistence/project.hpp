#pragma once

// DM-Persist — the project file, and the command journal that survives it.
//
// ★ THE FAILURE THIS EXISTS TO PREVENT, STATED FIRST: import 90 s + edit 3 h + close = nothing to
//   reopen. So the file is a BASE SNAPSHOT plus a JOURNAL. The snapshot is the current state and
//   loads in one pass; the journal is undo HISTORY and is never replayed to rebuild the document.
//   Replaying an unbounded journal from zero is O(history) and gets slower every time the user
//   saves, which is the same shape as the 1–2 s frames the previous editor died of.
//
// ★ A PROJECT FILE IS UNTRUSTED INPUT. It was written by a previous version of this program, or by
//   a disk that lied — and the user will trust it completely. Everything read back is re-validated
//   against the model's own laws before it reaches a Document: a stored form can express arguments
//   a typed call site cannot, which is exactly how `(actor, name)` outlived the signature that
//   allowed it.

#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/document-model/command_stack.hpp>

namespace echo::persist {

// The schema this build writes. `major` changes when an older file can no longer be parsed by the
// current reader; `minor` when it still can.
// ★ 3.0: every journal entry carries the STABLE identity of what it edits beside the id, because
//   the id does not survive a reload (see the note on `author_set_field`). A 2.x file still loads —
//   its snapshot format is unchanged — but its journal entries are refused one by one as payloads
//   this build cannot parse, which costs the undo history and never the document.
// 3.2 (SE-R): the snapshot carries each actor's scene_rows and scene_node after LS0's level section; a
//   3.1 or older project gets its scene nodes from the stored scene body at open (plan §4.2a G9).
// 3.3 (K3b): each carried shape's map1_position after the scene section, and after the scene carriage of
//   an ActorSet or scene-node journal entry; a 3.2 record without it reads with none. A 3.3 writer's importer
//   fills every actor's node, so an actor saved without one had it removed on purpose: the open leaves it so.
// 3.4 (BAKE_LIGHTS LM): the snapshot carries Document::lights, each with its LightId; a snapshot without the
//   section takes its lights once from the stored scene body at open (journal_lights.hpp kFirstSchemaWithLights).
// 3.5 (MATERIALS_SPLITTER P0): MaterialEdit and ModelEdit bodies, MaterialBody params and converted_from, MeshBody
//   lineage. Bodies that use none of them are written in their 3.4 form, so a 3.4 build still reads such a project.
// 3.6 (MAT_CONVBIND): a MaterialBody's stock texture bindings, which a route-4 conversion keeps. A body without any
//   is written in its 3.5 form; a 3.5 project reads with none.
// 3.7 (M1): the level facts carry the chosen gametype; a 3.6 project reads with none (the mode's public one).
// 3.10 (D2C): a hosted custom level's stock host and the sub-level it replaces, in the snapshot's last section.
//   A project that is not hosted is written as before; an older build refuses a hosted one (unknown section).
inline constexpr SchemaVersion kCurrentSchema{3, 12};   // 3.12: PERF_TABLES tag-5 native body edits, section 9; 3.11: EMK2-MATEDIT-3
// FW (2.7, rev 5 J4): a project holding origin records, or keeping an FW journal step, is stamped 4.m so a 0.2.x
// editor refuses it. 4.m and 5.m (kMergeSchemaMajor) hold the 3.m format: this maps both to 3.m and leaves every other version
// unchanged. Every 3.x comparison against a file's header goes through it.
SchemaVersion normalised_schema(SchemaVersion);
// Whether the project file at the path was saved in `threshold` or later, read from its header through
// normalised_schema, so a 4.m file is never judged to hold a later 3.x feature. False when it does not read.
bool saved_schema_at_least(const std::filesystem::path&, SchemaVersion threshold);
// material_api_tests' must-fail only: drop: a custom material's label is not written.
void set_matedit_label_mutant(bool drop);
// material_layers_tests' must-fail only: drop: a MaterialBody's label, user edits and look are not written.
void set_matbody_annotation_mutant(bool drop);
inline constexpr SchemaVersion kFirstSchemaWithSceneNodes{3, 2};
inline constexpr SchemaVersion kFirstSchemaKeepingNodeAbsence{3, 3};

// The oldest schema whose files carry a `ProjectSettings`. Anything below it has no level name to
// recover, and the only thing a migration could do is DEFAULT one — which is precisely the
// corruption D-29 exists to prevent. Such a file is refused by version, before it can reach a
// parser that would invent a name.
inline constexpr SchemaVersion kFirstSchemaWithSettings{1, 0};

// ★★ THE OLDEST SCHEMA WHOSE FILES NAME THEIR LAYOUT SPECS (defect D-33). Schema 1 wrote a body's
//    layout as the roster ORDINAL — a position, not an identity. Adding, inserting, removing or
//    regenerating a CR type renumbers that roster, so a 1.x file's stored ordinals refer to a
//    roster generation NOTHING IN THE FILE IDENTIFIES.
//
//    ★ SO 1.x IS REFUSED, NOT MIGRATED, AND THAT IS THE HONEST READING. Migrating would mean
//      picking a roster generation to reinterpret the ordinals against, and the file carries no
//      evidence of which one wrote it: a project saved before the geometry types were appended and
//      one saved after are both stamped 1.0 and are byte-indistinguishable at the version field.
//      A migration would therefore be a GUESS applied to bodies the user cannot inspect. Refusing
//      names the problem; guessing hides it. Re-import the level and re-apply the edits.
inline constexpr SchemaVersion kFirstSchemaWithNamedSpecs{2, 0};

// ── The journal ─────────────────────────────────────────────────────────────────────────────────
//
// ★ THE COMMAND FACTORY LIVES HERE, NOT IN document-model: `document-model` has another packet in
//   flight, and the frozen `model::Command` has no `serialize()` hook anyway.
//
// ★★ ONE CONSTRUCTION SITE, BOTH FORMS. A live `model::Command` and its `JournaledCommand` are two
//    representations of one edit, and `model::Command` has no `serialize()` hook -- adding one is a
//    contract change, and reading a command back out would need accessors that `document-model`
//    does not have and that I may not add there right now. Rather than ask for either, the drift
//    channel is removed by never letting the two forms be built separately: an authoring call
//    produces BOTH from the SAME arguments, in one place, and `rebind` runs the identical factory
//    from bytes. So `rebind(e).entry == e` is a real round-trip oracle on the representation, and a
//    field added to a command that is not added to its payload cannot compile.
struct AuthoredCommand {
    std::unique_ptr<model::Command> command;
    JournaledCommand                entry;
};

// ★★★ EVERY ENTRY CARRIES A STABLE IDENTITY BESIDE ITS id, AND THAT IS NOT BELT-AND-BRACES.
//
//   An ActorId is an ALLOCATION ARTIFACT (`14` §0) — which is exactly why the snapshot stores a
//   parent link as an INDEX and never as an id. The loader rebuilds the document through
//   `create_actor` in CANONICAL order (signed64 by nodeid) while an import creates actors in
//   ARCHIVE order, and the two are not the same order. MEASURED on mpl_arena_a: after one
//   save -> load, 1,458 of 1,459 actor ids and 37 of 40 resource ids address a DIFFERENT object.
//
//   So a journal that addressed only by id could not be re-hosted at all: an undo after a reopen
//   would write a field's before-image onto the wrong actor. The nodeid and the resource name are
//   AUTHORED identity — the same keys the engine itself uses — and they survive. `rebind_into`
//   resolves them against the document being opened and REFUSES an entry it cannot place.
Result<AuthoredCommand> author_set_field(ActorId, ActorNameHash, CsNameHash system,
                                         Symbol64 instance, FieldId, model::FieldValue next,
                                         model::FieldValue previous, std::string label);
Result<AuthoredCommand> author_set_transform(ActorId, ActorNameHash, const Trs& next,
                                             const Trs& previous);

// ★ A RESOURCE BODY AS ONE EDIT — the route the level's LOOK takes out of the inspector.
//
// ★★ IT REFUSES A BODY IT CANNOT WRITE DOWN, and that refusal is the whole point of routing the
//    edit through here. `SetResourceBodyCommand` can hold any `ModelFragment`; this journal can
//    serialize a `PostProcessBody` and nothing else yet. Returning the command anyway would put an
//    edit in the document that the journal silently dropped — the drift channel the single apply
//    path exists to close — so an unwritable body is Blocking (PRJ.JOURNAL.UNJOURNALABLE_BODY) and
//    no command comes back at all. Same law as the snapshot writer's PRJ.BODY.UNWRITABLE: a shape
//    we cannot handle refuses loudly, and is never carried and never quietly skipped.
Result<AuthoredCommand> author_set_resource_body(ResourceId, ResourceNameHash,
                                                 model::ModelFragment next,
                                                 model::ModelFragment previous, std::string label);

// Removes Document resources or replaces their bodies as ONE command, for the Mesh, Material and
// Texture bodies an import brings (bodies the snapshot can write). `after` empty removes the
// resource; undo restores it under its old id and position, so references to it stay valid and the
// Document comes back field for field. References inside the bodies are journalled by name.
struct ResourceChange {
    ResourceId                          id{};
    std::optional<model::ModelFragment> after;
};
Result<AuthoredCommand> author_resource_set(const model::Document&, std::span<const ResourceChange>, std::string label);
// Adds a resource the document does not hold; undo removes it. Refused when (kind, name) is taken.
Result<AuthoredCommand> author_resource_add(const model::Document&, model::ResourceKind, ResourceNameHash,
                                            model::ModelFragment body, std::string label);
// Several at once, as one edit. The caller gives each an id from next_resource_id on, so one can name another.
ResourceId next_resource_id(const model::Document&);
Result<AuthoredCommand> author_resources_add(const model::Document&, std::vector<model::Resource> added, std::string label);
// Moves resources to new names as ONE ResourceSet (CDN E5's Duplicate asset): each moved row is removed and added
// again under a fresh id and its new name, with its body or its rewrite; every other body that references a moved
// row by id is repointed to the fresh id, and `rewrites` replace the bodies they name. Undo restores every row under
// its old id and position.
struct ResourceMove {
    ResourceId       id{};
    ResourceNameHash name{};
};
Result<AuthoredCommand> author_resource_moves(const model::Document&, std::span<const ResourceMove>,
                                              std::span<const ResourceChange> rewrites, std::string label);

// Rebuilds a command from a journal entry, through the same factory that wrote it. The ids come out
// exactly as they went in, which is what makes `rebind(e).entry == e` a real round-trip oracle on
// the representation — and it is why this form must NOT be used to re-host a journal into a
// document that has been through a save/load. Use `rebind_into` for that.
Result<AuthoredCommand> rebind(const JournaledCommand&);

// Rebuilds a command AND re-addresses it against `doc`, resolving the entry's stored nodeid or
// resource name to whatever id this document minted for that object. An entry naming an object the
// document does not have is Blocking — PRJ.JOURNAL.UNRESOLVED_TARGET — and costs that one undo
// entry, never the project. Applying it anyway is the corruption this exists to prevent.
Result<AuthoredCommand> rebind_into(const JournaledCommand&, const model::Document&);

// The one open sequence (PERF_TABLES §3.7). `open_repairs` runs first, through the stack's editor. Section 9
// then cuts history at the newest entry that touches a table changed since the save, with every older entry;
// an entry that does not rebind drops itself and every older entry; the survivors get generation tokens
// newest to oldest. The caller pushes each with push_applied, oldest first, sealed.
struct BoundEntry {
    JournaledCommand                entry;
    std::unique_ptr<model::Command> command;
    std::string                     label;
};
Result<std::vector<BoundEntry>> bind_history(const LoadedProject&, model::Document& doc, model::CommandStack& stack,
                                             const std::function<void(model::DocumentEditor&)>& open_repairs);
// The section-9 record `save` writes for `journal` against `doc` (an empty payload when no entry holds a native
// edit), in the form `load` hands it to bind_history: the journal's last entry.
JournaledCommand journal_base_entry(const model::Document&, std::span<const JournaledCommand>);

// Several journaled steps as ONE compound entry: a gesture applied step by step (a paste, a split
// import) rebinds as one undo entry after a reopen.
JournaledCommand compound_entry(std::span<const JournaledCommand>, const std::string& label);

// The registered kinds, and one canonical sample per kind. ** THE ROUND-TRIP TEST ENUMERATES THESE
// RATHER THAN CARRYING ITS OWN LIST: a hand-written list silently stops covering the command type
// someone registers next week, which is the one it would most need to cover.
std::span<const std::string_view> journalled_kinds() noexcept;
Result<AuthoredCommand>           sample_of_kind(std::string_view kind);

// ── The project file ────────────────────────────────────────────────────────────────────────────
//
// ★ save() TAKES THE SETTINGS, AND IT HAS TO. `model::LevelToken` is opaque — its value is private
//   and friended to `IdentityFactory` and `PackageBuilder` alone — so no code here can write a
//   token into a file. The Document has no name either (`14` §1). Without the NAME a reloaded
//   project has no identity, and `identity-isolation` measures 17,664 bytes of mpl_arena_a's
//   package inside declared identity ranges: a null identity is 17,664 wrong bytes, not a detail.
//   The name is what round-trips, and it re-mints through `IdentityFactory::mint` on load — the
//   same route D-26 chose for `set_level_name`, for the same reason.
//
// The carried-file list is required: a project reopened without it exports
// only the files its Document holds, about half of a level. There is no overload without it, so a
// caller cannot overwrite a good list with an empty one by omission.
//
// The authored script graphs ride along the same way: required, as text this module does not parse
// (persistence sits below scripting), so an omitted list cannot quietly save a project without them.
// An event the user minted (EV1): its "<map>/<local>" name and the Symbol64 that name hashes to.
struct MintedEvent {
    std::string name;
    u64         hash{};
};
struct ScriptGraphText {
    std::string name;
    std::string text;   // script::serialize
};
// `level_script_host` is the nodeid level-wide graphs attach to, chosen once per project so it does
// not move; it rides at the end of the graph section, which files without one leave unchanged.
//
// `derived_lighting` is the level's derived lighting record, as text the shell owns (ui/derived_lighting.hpp).
// It lives inside the file, not beside it, so every save path (save, autosave, the save after a recover)
// carries it with the document it belongs to.
//
// `history_cut` names the edit the saved history starts after, when older history was dropped (an
// attach or stock toggle has no rebinder); empty when the history is whole.
Status save(const model::Document&, const ProjectSettings&, std::span<const JournaledCommand>,
            const model::CarriedSet&, std::span<const ScriptGraphText>, const std::filesystem::path&,
            std::optional<u64> level_script_host = std::nullopt, std::string_view derived_lighting = {},
            std::string_view history_cut = {}, std::span<const MintedEvent> minted_events = {});
// The same file, with `derived_lighting` streaming the record straight into its section (FWR-128): no copy of it
// is ever held as text. A writer that writes nothing leaves the section out, as an empty record does. It is called
// twice (to size the section, then to write it), so it must write the same bytes both times.
Status save(const model::Document&, const ProjectSettings&, std::span<const JournaledCommand>,
            const model::CarriedSet&, std::span<const ScriptGraphText>, const std::filesystem::path&,
            std::optional<u64> level_script_host, const std::function<void(std::ostream&)>& derived_lighting,
            std::string_view history_cut = {}, std::span<const MintedEvent> minted_events = {});
// The derived lighting record a project was saved with; empty for a file saved without one.
Result<std::optional<std::string>> read_derived_lighting(const std::filesystem::path&);

// The carried list a project was saved with. Empty for a file saved before the list existed.
Result<model::CarriedSet> read_carried(const std::filesystem::path&);
// The script graphs a project was saved with. Empty for a file saved before they were; Blocking
// (PRJ.READ.GRAPHS_CORRUPT) for a section that cannot be read, so an open never drops them.
Result<std::vector<ScriptGraphText>> read_script_graphs(const std::filesystem::path&);
// The level script host saved with the graphs; nullopt for a project that never chose one.
Result<std::optional<u64>> read_level_script_host(const std::filesystem::path&);
// The history cut saved with the project; empty when none was.
Result<std::string> read_history_cut(const std::filesystem::path&);
// The minted events saved with the project; empty when none were. Blocking (PRJ.READ.EVENTS_CORRUPT)
// for a section that cannot be read, so an open never drops the names its graphs listen for.
Result<std::vector<MintedEvent>> read_minted_events(const std::filesystem::path&);

// ── SR-MAP-ROSTER, and why the check lives HERE ─────────────────────────────────────────────────
//
// ★★ `IdentityFactory::mint` IS TOTAL AND THAT IS CORRECT. It is a hash; it returns a token for any
//    string and cannot fail. Pushing roster validation into it would put policy in a primitive.
//    But a total function cannot signal failure, so a name it cannot honour becomes a WELL-FORMED
//    TOKEN POINTING AT NOTHING — and the firewall that makes tokens unreadable also makes a wrong
//    one undetectable by inspection. THE BOUNDARY THAT OWNS THE CONTEXT OWNS THE CHECK, and the
//    boundary holding the roster is this one.
//
//    The consequence of getting it wrong is silent and total: if `self_ref`, `actordata` and
//    `rad_hash(level_name)` drift, `CreateComponentSystems` never runs — no crash, no message, the
//    level simply does nothing, and no offline check sees it.
//
//    A project's OWN name is not checked against the roster: a new map the user invents is not a
//    stock level. Its PARENT is, because a parent must be a gamespace that already exists.
struct RosterEntry {
    std::string name;
    std::string parent_name;   // empty for the root gamespace
};

// Reads `registry/level_roster.tsv`. Every row is re-verified with our own rad_hash against the
// `self_hash` column, so a hand-edited roster cannot admit a name that does not hash to its own key.
Result<std::vector<RosterEntry>> read_level_roster(const std::filesystem::path&);

// Installed once by the shell at startup. Until it is, `load()` REFUSES any project that declares a
// parent — an unvalidated parent is the silent-failure path, so "cannot check" resolves to "will
// not load", never to "load it anyway".
void install_level_roster(std::vector<RosterEntry>);
bool level_roster_installed() noexcept;

// The three frozen readers. `load` is `read_raw` + `migrate_and_parse`, kept separate so the shell
// can see a file's schema version before deciding whether to open it.
Result<RawProject>    read_raw(const std::filesystem::path&);
Result<LoadedProject> migrate_and_parse(RawProject);
Result<LoadedProject> load(const std::filesystem::path&);

// ── Autosave ────────────────────────────────────────────────────────────────────────────────────
// Written BESIDE the project and never over it: a crash must not be able to destroy the last
// DELIBERATE save. The shell offers to adopt one it finds newer than the project it is opening.
std::filesystem::path autosave_path_for(const std::filesystem::path& project);
Status write_autosave(const model::Document&, const ProjectSettings&,
                      std::span<const JournaledCommand>, const model::CarriedSet&,
                      std::span<const ScriptGraphText>, const std::filesystem::path& project,
                      std::optional<u64> level_script_host = std::nullopt,
                      std::string_view derived_lighting = {}, std::string_view history_cut = {},
                      std::span<const MintedEvent> minted_events = {});
// The same autosave, with the lighting record streamed as save's writer overload streams it.
Status write_autosave(const model::Document&, const ProjectSettings&,
                      std::span<const JournaledCommand>, const model::CarriedSet&,
                      std::span<const ScriptGraphText>, const std::filesystem::path& project,
                      std::optional<u64> level_script_host, const std::function<void(std::ostream&)>& derived_lighting,
                      std::string_view history_cut = {}, std::span<const MintedEvent> minted_events = {});

}  // namespace echo::persist
