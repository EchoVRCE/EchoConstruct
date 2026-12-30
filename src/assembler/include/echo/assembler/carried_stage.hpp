#pragma once

// The export of a level that carries files the model does not decode.

#include <span>

#include <echo/assembler/package.hpp>
#include <echo/document-model/carried.hpp>

namespace echo {

struct BakeStageInput;
struct ScriptReach;

// Adds each carried file under the level's name and re-keys it through `write_identity` at the
// census offsets: the level's own hash becomes the Document's identity and the parent's becomes
// its parent. A carried type the model already emitted under the level's name is refused, since
// two producers of one file cannot both ship. A component-record file keeps only the records whose
// owner ships, and ships even when none does.
// `replaced`: types a bake wrote this export; their carried copies are not emitted.
// `dropped`: sorted (type, name) of the map's own files this export no longer ships.
// The map holds copied cosmetic items, so the export ships CR15NetRewardItemCRWin10 (merged into the level's own
// table, or a fresh one when the level has none) and its component space must declare that system.
bool ships_reward_copies(const model::Document&);
void emit_carried(std::span<const model::CarriedBlob>, AssembleCtx&, std::span<const ResourceTypeHash> replaced,
                  std::span<const std::pair<u64, u64>> dropped);

// The ONE export path for an imported level: the Document's artifacts plus its undecoded files,
// under the `known_open_blockers` refusal policy. With an empty span it is exactly
// `assemble_document_only(doc)`, which is why that one says so in its name.
// `stock` reads the game's files a material edit lowers over; without it a Document holding one refuses.
// `deleted_backdrop`: the deleted backdrop pieces' world triangles (meshlist_piece_triangles); the world collision
// they cover is cut out. `label`: how messages name an actor (package.hpp ActorLabeler). `scripts`: what the level's
// scripts reach (level_script_reach); null ships no automatic culling.
Result<Package> assemble_or_refuse(const model::Document&, std::span<const model::CarriedBlob>,
                                   const StockFileFetch* stock = nullptr,
                                   std::span<const std::array<Vec3, 3>> deleted_backdrop = {},
                                   const ActorLabeler& label = {}, const ScriptReach* scripts = nullptr);
// The same, shipping `bake` (BAKE design 4.7): its files replace the carried level files of their
// types, placement binds its ChartPlan and the scene takes its irradiance block.
Result<Package> assemble_or_refuse(const model::Document&, std::span<const model::CarriedBlob>,
                                   const BakeStageInput& bake, const StockFileFetch* stock = nullptr,
                                   std::span<const std::array<Vec3, 3>> deleted_backdrop = {},
                                   const ActorLabeler& label = {}, const ScriptReach* scripts = nullptr);

}  // namespace echo
