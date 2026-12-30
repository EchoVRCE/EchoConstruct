#pragma once
// FW-ORIGIN (FEATURES_MASTER_DESIGN 2.7): Document::feature_origins, the one stored answer to "which FW gated
// offer made this". Its journal step, the copy carriers, the schema stamp and the 0.2 copy's document half. Section 2.7
// is the contract; these comments summarise it.
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/persistence/project.hpp>

namespace echo::persist {

// `added` upserted by (subject, key, gate) and `removed` taken out, as one journaled step that composes into
// author_compound (the author_derived_marks pattern, derived_marks.hpp:17), so a placement and its records are one
// undo entry. rev 5, J1 (frozen; C and E both build to it): with `added` and `removed` both empty it returns
// std::nullopt, never an empty journaled step, so no caller can append one by accident (the optional forces the
// test at every call site). It also returns std::nullopt when the step would change nothing (every added row is
// already there and no removed triple is), so test the optional, never the spans. An FW journal entry therefore always
// changes at least one record. The step stores absolute tables built from the document it is given: put at most one
// in a compound, or build each later one against the document the earlier one leaves, or the later one brings back
// what the earlier one removed.
std::optional<AuthoredCommand> author_set_feature_origins(const model::Document&,
                                                          std::span<const model::FeatureOrigin> added,
                                                          std::span<const model::FeatureOrigin> removed,
                                                          std::string label);
// The records a copy should carry: for each (source nodeid, copy nodeid), every Actor record of the source whose
// `carry` is true, with key = the copy, group = 0, index = 0, same gate, graph and carry. Pure, O(pairs log records).
std::vector<model::FeatureOrigin> carried_origins(const model::Document&,
                                                  std::span<const std::pair<ActorNameHash, ActorNameHash>> copies);
// rev 4, H1: every Actor record keyed on one of `nodeids` (pure, O(n log records)). removal_command passes the leaving
// nodeids and the actor-insert body `insert` (edit_ops.cpp:1129) passes the entering ones; each puts the result in
// `removed` of author_set_feature_origins inside its own compound. rev 5, J1 (frozen): each appends that step ONLY
// when the result is non-empty. With no record on any nodeid involved, removal_command and insert return exactly
// what they return at 905d01982 (a bare actor-set entry when no light follows, edit_ops.cpp:1305), byte for byte.
std::vector<model::FeatureOrigin> origins_keyed_on(const model::Document&, std::span<const u64> nodeids);
// rev 4, H2: the schema the project writer stamps. kCurrentSchema (3.12) unless the document holds a record, or a
// journal entry the file keeps holds, at any depth, a feature-origins step whose `added` or `removed` is non-empty
// (rev 5, J1: an empty one counts for nothing, though J1's rule means none is ever written); then
// {4, kCurrentSchema.minor}; 5 overrides both. The kept journal is the whole saved history: it is not bounded and survives reopen
// (rev 5, J2), so one FW step keeps the stamp until the history is cut.
SchemaVersion written_schema(const model::Document&, std::span<const JournaledCommand> kept_journal);
inline constexpr u16 kOriginSchemaMajor = 4;
// A document holding Quest merge settings, the automatic zone choice or a model's own detail levels is stamped 5.m, so an
// editor that would drop them refuses the file instead. 5.m holds the 3.m format.
inline constexpr u16 kMergeSchemaMajor = 5;

// rev 6, K2: a ModeGraph record's key, fnv1a-64 of the graph's name. Build (FW-PARTS) writes it and the snapshot
// reader checks it, so the two cannot disagree.
u64 mode_graph_origin_key(std::string_view graph_name) noexcept;

// FWR-30 R3b: the gate a rebuild gives a live subject the damaged bytes still name when no source says which feature
// made it. No features.tsv row has it, so the subject stays listed as a feature not tested in game yet.
inline constexpr std::string_view kUnprovenOriginGate = "origins.unproven";

// Blocking PRJ.ORIGINS.DAMAGED, which names `what` and "Rebuild origin records", while
// Document::damaged_feature_origins is non-empty; std::nullopt otherwise. Only the 0.2 copy asks: it leaves gated
// objects out by these records.
std::optional<Diagnostic> damaged_origins_refusal(const model::Document&, std::string_view what);

// FWR-30 R2: the kept journal holds the whole records history. Its first records step, at any depth, is an ordinary
// one whose `previous` is empty and that was not written while the records were damaged, and every records step reads.
// Records change only through journaled steps that store absolute tables, so the union of those tables then holds
// every record the map ever had. A step written on a damaged map is marked: its `previous` lacks what only the damaged
// bytes hold.
bool origin_history_complete(std::span<const JournaledCommand> kept_journal);

// FWR-30 "Rebuild origin records": re-derives the records of a document whose records section is damaged, fail
// closed, as one undoable journaled step that also retires the damaged bodies. It only adds records, never removes
// one, and where two sources disagree on `carry`, true wins. The rows are:
// - R1: the current records, every row each damaged body reads before its damage, and every records table the kept
//   journal holds at any depth, with their real gates;
// - R2: when origin_history_complete(kept_journal), nothing more;
// - R3: otherwise also `recognised` (the registered origin recognisers' rows, with real gates), and a
//   kUnprovenOriginGate row on each actor, resource, and graph in `graph_names` whose key the damaged bytes hold at
//   any offset and that has no row yet.
// No other subject gets a record: content no FW gated offer made is never a use (2.5). std::nullopt when nothing is
// damaged. O((damaged bytes + journal + subjects + recognised) log rows).
enum class RebuildReason : u8 { Kept, Recognised, Damaged };

struct OriginRebuild {
    AuthoredCommand                   step;
    std::vector<model::FeatureOrigin> added;     // the rows the step adds, for the report
    std::vector<RebuildReason>        reasons;   // one per `added` row
    bool                              history_complete{};
};
std::optional<OriginRebuild> author_rebuild_feature_origins(const model::Document&,
                                                            std::span<const JournaledCommand> kept_journal,
                                                            std::span<const std::string> graph_names,
                                                            std::span<const model::FeatureOrigin> recognised,
                                                            std::string label);

// rev 5, J2: "Save a copy for EchoConstruct 0.2". Pure; the open project is not touched. `leave_out_actors` and
// `leave_out_resources` are the subjects of unchecked uses (the ui layer computes them from the seam's
// unchecked_uses, 2.0 item 16). The result: a copy of the document with every leave-out actor removed by ONE call,
// author_delete_and_unpin(copy, every leave-out actor) (rev 6, K5), applied on a CommandStack over the copy; every
// leave-out resource removed through its gate's registered remover (below); then the left-in check (rev 6, K3): no
// leave-out nodeid and no leave-out resource key may still be in the copy, else PRJ.V02COPY.LEFT_IN naming the item
// and its feature. (Rev 7, L3: `feature_origins` is NOT emptied here; ui::save_v02_copy runs the seam's scan over
// the copy before it decides which records are written, 2.7 copy step 4.) Then the journal suffix to save: the
// entries after the last FW entry, or none when anything was left out. An FW entry is one holding, at any depth, a
// feature-origins step or a journal kind that is not in `kPreFwJournalKinds`. `history_cut` is the label of the
// last dropped entry, empty when nothing was dropped. A leave-out nodeid or resource key that is absent from the
// document is skipped.
// F (FWR-1): the label Undo shows for a journal entry (a Compound's own label, else its command's, else its
// kind). V02Copy::history_cut and the ui's mode-part cut name the last dropped entry with it.
std::string journal_entry_label(const JournaledCommand&);

struct V02Copy {
    model::Document                   doc;
    std::size_t                       keep_from{};   // kept journal = journal[keep_from..]
    std::string                       history_cut;
    std::vector<model::FeatureOrigin> dropped_records;   // every record, for the warning
};
Result<V02Copy> v02_copy(const model::Document&, std::span<const JournaledCommand> journal,
                         std::span<const u64> leave_out_actors, std::span<const u64> leave_out_resources);
// A Resource-record gate's remove step as a pure body over a document (the step its packet's own Remove uses, 2.7
// rule 3). SCREENS3, COSMETICS and MODELS each register one per gate from their own file. rev 6, K3 (frozen): the
// remover returns a command that removes the resource AND every reference to it, or refuses with a Blocking
// diagnostic whose text is the reason, in user words. It never returns success without removing the resource;
// v02_copy's left-in check catches one that does. v02_copy refuses, writing nothing: PRJ.V02COPY.NO_REMOVER (naming
// the item and its feature) for a leave-out resource whose gate has no remover, and PRJ.V02COPY.REMOVER with the
// remover's own reason for a refusal. Fail closed.
using ResourceRemover = Result<AuthoredCommand> (*)(const model::Document&, u64 resource_key);
struct ResourceRemoverRegistration { ResourceRemoverRegistration(std::string_view gate, ResourceRemover); };


// F (2.7 J2): the journal kinds 0.2.1 replays, as registered at the FW base 781a7ecb6 (M0 re-checks them at the 0.2.1
// tag; fw_origin_prefw_kinds pins them to journalled_kinds() minus FW's own). A constant, because journalled_kinds()
// grows with FW's kinds. An entry holding, at any depth, a kind not listed here is an FW entry.
inline constexpr std::array<std::string_view, 28> kPreFwJournalKinds{{
    "ResourceSet", "ActorSet", "Reparent", "Compound", "SetField", "SetActorTransform", "SetResourceBody",
    "SetLevelFacts", "SetExportName", "SetParentLevel", "SetSceneRows", "SetSceneNode", "sound.inherited.remove",
    "LightAdd", "LightSet", "LightDelete", "SetScriptConst", "SetCanvasEdit", "SetStockGraphEdits",
    "SetHiddenBackdrop", "SetBackdropMaterials", "SetBackdropSource", "SetDeletedBackdrop", "SetKeptBakes",
    "SetVisZones", "SetVisRules", "SetQuestOverrides", "SetDerivedMarks",
}};

// F, test only: the 2.7 must-fail mutants of v02_copy (remover-declines, remover-noop, nested-leave-outs,
// keeps-fw-entry).
namespace detail {
enum class V02CopyMutant : u8 { None, IgnoreRemoverRefusal, NoLeftInCheck, DeleteOneAtATime, KeepWholeHistory };
void set_v02_copy_mutant(V02CopyMutant) noexcept;
}  // namespace detail

}  // namespace echo::persist
