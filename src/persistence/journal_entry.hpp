#pragma once
// The journal's command-kind registry row (project.cpp lists the core kinds). FROMSCRATCH kinds register
// from their own files so no two packets edit project.cpp.
#include <span>
#include <string_view>
#include <vector>

#include <echo/persistence/project.hpp>

#include "bytes.hpp"

namespace echo::persist::journal {

struct Entry {
    std::string_view kind;
    // Parses a payload and returns the authored pair, or a null command when it does not parse.
    // `doc` is the document the entry is being re-hosted into, or null when the caller only wants
    // the entry rebuilt as written; `unresolved` is set when a doc was given and the entry names an
    // object it does not contain, which is a different failure from a payload that will not parse.
    AuthoredCommand (*read)(ByteReader&, const model::Document*, bool* unresolved);
    // One canonical instance, so the round-trip oracle can enumerate the registry instead of
    // carrying a hand-written list that stops covering whatever is registered next.
    AuthoredCommand (*sample)();
};

std::span<const Entry> level_journal_entries() noexcept;   // journal_level.cpp (LS0)
std::span<const Entry> scene_journal_entries() noexcept;   // journal_scene.cpp (SE)
std::span<const Entry> scene_node_journal_entries() noexcept;   // journal_scene_node.cpp (SE-R; SEAMS-1b)
std::span<const Entry> inherited_journal_entries() noexcept;   // inherited.cpp (IH)
std::span<const Entry> light_journal_entries() noexcept;   // journal_lights.cpp (BAKE_LIGHTS LM)
std::span<const Entry> script_const_journal_entries() noexcept;   // journal_script_const.cpp (S4P)
std::span<const Entry> canvas_edit_journal_entries() noexcept;    // journal_canvas_edit.cpp (U1a)
std::span<const Entry> backdrop_journal_entries() noexcept;   // journal_backdrop.cpp (BACKDROP)
std::span<const Entry> kept_bake_journal_entries() noexcept;   // journal_kept_bakes.cpp (LIGHTFIX29)
void write_kept_bakes(ByteWriter&, const std::vector<ActorNameHash>&);
bool read_kept_bakes(ByteReader&, std::vector<ActorNameHash>&);
std::span<const Entry> quest_override_journal_entries() noexcept;   // journal_quest_overrides.cpp (QO1)
void write_quest_overrides(ByteWriter&, const model::QuestOverrides&);
bool read_quest_overrides(ByteReader&, model::QuestOverrides&);
// The layer holds what an editor from before the Quest merge would drop: see kMergeSchemaMajor.
bool quest_overrides_need_newer_editor(const model::QuestOverrides&) noexcept;
std::span<const Entry> derived_mark_journal_entries() noexcept;   // journal_derived_marks.cpp (CDN E5)
void write_derived_marks(ByteWriter&, const std::vector<model::DerivedMark>&);
bool read_derived_marks(ByteReader&, std::vector<model::DerivedMark>&);
std::span<const Entry> feature_origin_journal_entries() noexcept;   // journal_feature_origins.cpp (FW-ORIGIN)
// The readers refuse anything Document::feature_origins may not hold (unsorted, a duplicate triple, an unknown
// subject, an empty gate, a ModeGraph record whose key is not its graph name's).
void write_feature_origins(ByteWriter&, const std::vector<model::FeatureOrigin>&);
bool read_feature_origins(ByteReader&, std::vector<model::FeatureOrigin>&);
// True when the entry holds, at any depth through Compound entries, a feature-origins step that changes a
// record. An entry of either kind that does not parse counts as holding one (fail closed: stamp 4.x).
bool holds_feature_origin_step(const JournaledCommand&);
// fw_origin_tests --mutant: each value breaks one FW-ORIGIN rule so that its must-fail row can go red. The editor never
// sets one.
enum class OriginMutant : u8 {
    None,
    UndoKeeps,             // SetFeatureOriginsCommand::revert applies `next`
    EmptyStepJournaled,    // author_set_feature_origins: both nullopt returns skipped
    ReopenDrops,           // read_snapshot: the records section is read but not applied
    StampAlways4,          // written_schema: always {4, minor}
    StampIgnoresJournal,   // written_schema: the kept-journal walk is skipped
    ReaderAs4x,            // migrate_and_parse: `read_as` is the raw header
    FactsAs4x,             // saved_schema_at_least: compares the raw header
    DamagedExports,        // damaged_origins_refusal: never refuses
    DamageLaundered,       // write_snapshot: the damaged-records section is not written
    RebuildDropsGates,     // author_rebuild_feature_origins: only the rows read before the damage, nothing else
    RebuildUndoKeeps,      // RebuildFeatureOriginsCommand::revert: does nothing
    RebuildHistoryDistrusted,   // origin_history_complete: always false, so a complete history still adds rows
    RebuildGatesEveryActor,     // author_rebuild_feature_origins: every actor with no row gets an unproven one
    RebuildDamagedStepProves,   // origin_history_complete: a step written while damaged proves like any other
};
void         set_origin_mutant(OriginMutant) noexcept;
OriginMutant origin_mutant() noexcept;
void write_backdrop_pieces(ByteWriter&, const std::vector<model::BackdropPiece>&);
bool read_backdrop_pieces(ByteReader&, std::vector<model::BackdropPiece>&);
void write_backdrop_materials(ByteWriter&, const std::vector<model::BackdropMaterial>&);
bool read_backdrop_materials(ByteReader&, std::vector<model::BackdropMaterial>&);
void write_backdrop_source(ByteWriter&, const model::BackdropSource&);
bool read_backdrop_source(ByteReader&, model::BackdropSource&);
std::span<const Entry> stock_graph_journal_entries() noexcept;   // journal_stock_graph.cpp (X1c)
std::span<const Entry> vis_zone_journal_entries() noexcept;   // journal_vis_zones.cpp (VISZONES)
// The vis-zone model and rule list, shared by the journal kinds and the snapshot sections. The readers refuse
// anything Document::vis_zones and Document::vis_rules may not hold.
void write_vis_zones(ByteWriter&, const model::VisZoneModel&);
bool read_vis_zones(ByteReader&, model::VisZoneModel&);
void write_vis_rules(ByteWriter&, const std::vector<model::VisObjectRule>&);
bool read_vis_rules(ByteReader&, std::vector<model::VisObjectRule>&);

// One asset's stock graph edit list, shared by the journal kind and the snapshot section.
void write_stock_graph_ops(ByteWriter&, const std::vector<model::StockGraphEdit>&);
bool read_stock_graph_ops(ByteReader&, std::vector<model::StockGraphEdit>&);

}  // namespace echo::persist::journal
