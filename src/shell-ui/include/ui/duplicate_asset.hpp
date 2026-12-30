#pragma once
// CDN E5: Duplicate asset, the editor command (CDN_DESIGN 10.3). A game asset the map holds moves to the map's own
// name, the map's uses of it are re-pointed, and the copy is marked derived_from the game's asset, all as one undo
// step. The user then edits the copy; the game's asset stays as it ships.
#include <filesystem>
#include <optional>
#include <vector>

#include <echo/distribution/derived_mark.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::dist {
class StockIndex;
}

namespace echo::ui {

class EditorController;

Status duplicate_asset(EditorController&, ResourceId);
// By key, for the agent's resource.duplicate. An asset duplicated before is not copied again: the result names
// the existing copy.
Result<ResourceId> duplicate_asset_by_key(EditorController&, model::ResourceKind, u64 name);
// The derived_from source of the game asset (kind, name): its record type, key and corpus sha256, or none when the
// game has no such asset. The caller names the copy (the mark's kind and name) and journals the mark with it.
Result<std::optional<model::DerivedMark>> stock_source_mark(const EditorController&, model::ResourceKind, u64 name);
// The game's stock index for `corpus`, loaded once per corpus and shared by every reader in the shell.
Result<const dist::StockIndex*> stock_index_for(const std::filesystem::path& corpus);
// Whether stock_index_for answers without waiting. The first question starts the reading on a worker.
bool stock_index_ready(const std::filesystem::path& corpus);
// Duplicate asset's plan for the game asset (kind, name), not applied. A caller that holds an open undo step
// journals it there, so the copy and the caller's own edit undo together.
Result<model::DuplicatePlan> duplicate_plan(const EditorController&, model::ResourceKind, u64 name);
// The Fix of NEVRMAP.STOCK_KEY_CHANGED (nevrmap::kFixDuplicate), which names the shipped record (type, name).
Status duplicate_asset_fix(EditorController&, u64 record_type, u64 name);

// The export's carrier of the marks (AUDIT4 D10): the document's derived_from marks as the .nevrmap writer takes
// them in NevrmapOptions::derived_marks. The export call passes every one; a mark left out ships as STOCK_BLOCKS.
// Defined in the shell-ui library (play_job.cpp), so tests and the Play job call this one copy.
std::vector<nevrmap::StockMark> stock_marks_of(const model::Document&);

}  // namespace echo::ui
