#pragma once

// Putting a bake into the package (BAKE design 4.6/4.7). BK-S declares the stage and freezes its
// refusal policy; BK10 implements the emission.

#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/carried.hpp>
#include <echo/document-model/document.hpp>

namespace echo {

struct BakeStageInput {
    bakes::BakeState  bake;
    bakes::StockState stock;
    bakes::BakeKeys   keys;
    bool require_fresh_lighting{};   // per part, switched per ship with bakes::kShippedBakeParts (4.7)
    bool require_fresh_probes{};
    // A blank map whose bake wrote no volumes (or that ships no bake): bakes::encode_sky_volumes' block and
    // textures, spliced and written in place of the source level's volumes, which lit the world it removed.
    std::shared_ptr<const bakes::LightingArtifacts> sky_volumes;
};

// BAKE.STALE (Blocking) when a part that must be fresh is non-stock and missing or keyed to other
// inputs. Probes are only required over lighting that is itself fresh or stock (V2-1): until the
// lighting part can bake, a geometry-edited map ships stock lighting and stock probes.
Status bake_stage_policy(const BakeStageInput&);

// Refuses by the policy above, then writes every file of the shipped parts through its codec
// (light map, texture arrays and volumes, reflection cubes); a file that does not decode refuses
// BAKE.ARTIFACT. Placement binds the lighting part's ChartPlan and the scene takes its irradiance
// block through bake_input(ctx) (package.hpp). assemble_or_refuse(doc, carried, input) runs it.
// Whether placement binds `plan` to the props `doc` places now, the decision behind PLC.SI.CHART_ROWS: every
// chart row is claimed by a placed prop and no prop has charts in two sets. A moved prop still claims its
// rows and an added one claims none (it ships unlit); a deleted lit prop leaves its rows unclaimed.
bool chart_plan_places(const model::Document& doc, const bakes::ChartPlan& plan);

// `plan` without the chart rows of the props `gone` (nodeids), for a copy of the level that leaves them out.
bakes::ChartPlan chart_plan_without(bakes::ChartPlan plan, std::span<const u64> gone);

struct ExportProbes;

// The static-instance table and LIGHTUV pool the export ships for `doc`, built from `stock` (the level's
// table): one row per placed prop, a copy taking its source's row under its own mesh keys, and with
// `lighting` each row bound to its chart's set and each model pointed at the CGLightMap page the bake packed
// it into (SAssetData +16, the engine's per-model page). The viewport binds a bound bake through this same
// function, so it binds what the game reads. A Blocking issue refuses the export; the tables still come back
// when only the layout differs from the bake's (a stale bake). Nothing when no table can be made.
struct StaticInstanceTables {
    codecs::StaticInstanceResource  file;
    std::optional<std::vector<u32>> pool;   // the LIGHTUV pool shipped with it; none when the level has none
};
std::optional<StaticInstanceTables> plan_static_instance_tables(const model::Document& doc, codecs::StaticInstanceResource stock,
                                                                const bakes::LightingArtifacts* lighting, const ExportProbes* probes,
                                                                std::vector<Diagnostic>& issues);

std::unique_ptr<AssemblerStage> make_bake_stage(BakeStageInput);

// The level files (named like the level) the shipped parts replace: the carried copies of these
// types are not emitted.
std::vector<ResourceTypeHash> bake_replaced_level_files(const BakeStageInput&);

// Load-list rows as (type, name): `add` goes through extend_load_list's `shipped` (listed only when
// not already listed), `drop` through its `withdrawn` (the stock ids the bake replaced).
struct BakeLoadListRows {
    std::vector<std::pair<u64, u64>> add, drop;
};
BakeLoadListRows bake_load_list_rows(const BakeStageInput&);

// A re-opened map's own textures (CarriedFile::name != 0, with their pixel sidecars) that its scene's
// volumes or its carried lightmap name and this bake no longer writes: an earlier bake's extras, which
// leave the package and its load list. Sorted (type, name). Refuses when the scene or lightmap it must
// read does not decode.
Result<std::vector<std::pair<u64, u64>>> stale_baked_files(const model::Document&, std::span<const model::CarriedBlob>,
                                                           const BakeStageInput&);

}  // namespace echo
