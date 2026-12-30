#pragma once

// The mesh stage, exposed so it can be added to the pipeline and driven by an oracle.
//
// ★ IT IS IN THE PIPELINE. `build_stages()` in src/assembler/assemble.cpp pushes it after
//   `EmitComponentCRs` and before `Integrity`, and the roster row it needs
//   (SR-FMT-CGINSTANCEDMODELRESOURCEWIN10) is in src/spec-registry/layouts.cpp. Do NOT register it
//   a second time: this header used to say the line was still missing, and a reader who followed
//   it would emit every mesh artifact twice.

#include <memory>
#include <optional>
#include <string>
#include <unordered_set>

#include <echo_contracts.hpp>
#include <echo/assembler/package.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/movable_look.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_mesh_stage();

// The models the Document's CInstanceModelCR rows draw, by asset name.
std::unordered_set<u64> dynamic_models(const model::Document& doc);

// The stock shaderset row a movable import's model draws with, and the stock dynamic model whose material at that row
// carries the row's constants and texture map.
struct LitMovableSource {
    codecs::DynamicInstancing row;
    u64                       model{};
};

// Only a lit movable row qualifies: on a stock dynamic model without a lightmap, an opaque shaded material (type 1,
// blend 0, layer0.enableshadingresponse 1), a pixel shader that reads no vertex COLOR and a vertex shader that reads no
// second UV set. The level's own stock movables come first (the row they draw most, a tie keeping the lowest); a level
// with none borrows a stock generic one. An effect row (the true blank's disc bubble: unlit, emission only) drew the
// import black, and a lightmapped row (it samples a lightmap the import does not have) drew it blown-out white.
std::optional<LitMovableSource> lit_movable_source(const StockFileFetch& stock, const std::unordered_set<u64>& drawn,
                                                   const std::unordered_set<u64>& document_meshes);

// The movable row authored when the level has no lit movable of its own: mpl_tutorial_podium_dynamic_disc_spawner,
// whose rows draw cmn_paint_powdercoat_base_grey_dark/light, plain lit paint.
inline constexpr u64 kFallbackLitMovableModel = 0x21BA2E055DD02851ull;

// The stock movable row whose shaders draw `material` (a CGMaterialResource) as fixed scenery's do. A shader reads its
// material's constants by place and has no layer the material's shader has beyond its own, so the row must be one stock
// draws a material of the same constant table, type, blend mode, coupled flags and texture inputs with.
// None for a material with a shader of its own: its rows fit no other material.
std::optional<codecs::DynamicInstancing> movable_row_like(const StockFileFetch& stock, const std::vector<u8>& material);

// What a movable mesh of the Document draws instead of one of the Document's materials.
struct MovableWear {
    codecs::DynamicInstancing row;               // shaderset 0: the level's lit movable row
    ResourceNameHash          material{};        // the material's own name, or that of `twin`
    std::vector<u8>           twin;              // a game material written again for `row`; empty when it fits as it is
    std::optional<codecs::MovableHost> host;     // an authored material: the host it is written for
    bool                      nearest{};         // the row can't show all of the look
};
MovableWear movable_wear(const model::Document&, const StockFileFetch* stock, const model::Resource& material);

// Must-fail lever for unbaked_import_tests: every stock dynamic row qualifies, so a movable import draws with the row the
// level's stock movables draw most whatever its shader (the export before MOVABLE4).
void set_any_movable_row_fault(bool any_row);

// ASM.MESH.TANGENTS heal: a normal-mapped mesh whose vertices carry no tangent (a Document that skipped import,
// or a tool that wrote none) gets the import's UV-gradient tangents on those vertices; vertices with a tangent
// keep theirs. The Warning names `model_name`. Under --mutant tangents-refuse it refuses, as export used to.
Result<model::MeshBody> with_generated_tangents(const model::MeshBody& body, const std::string& model_name,
                                                const std::string& subject);

}  // namespace echo
