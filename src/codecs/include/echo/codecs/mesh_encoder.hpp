#pragma once

// The WRITE half of CGInstancedModelResourceWin10. `mesh_resource.hpp` decodes the pair; nothing in
// this tree turned a model back into those bytes, so an authored mesh reached the Document and
// stopped there. This is that missing half.
//
// ★★ WHY THIS IS A SEPARATE FILE AND NOT MORE OF `mesh_resource.cpp`. The decoder is another
//    engineer's and is not modified here. That has a real cost, recorded rather than hidden: the
//    slot table and the payload walk exist in BOTH files. They are derived from the same engine
//    functions and `mesh_encoder_tests` asserts the two agree on every stock file, so a divergence
//    is a test failure rather than a silent fork -- but the right end state is one table in one
//    file, which needs an edit to `mesh_resource.cpp` that this packet may not make.
//
// ★★★ WHAT AN ENCODE IS A FUNCTION OF. `MeshResource` is a LOSSY view: the decoder keeps the
//     fields a renderer needs and drops the rest of every record. An encoder fed only that view
//     cannot reproduce a stock file, and one that zero-filled the difference would pass on any
//     corpus whose unmapped bytes happen to be zero. So the residue is carried EXPLICITLY, as
//     bytes, in `MeshImage` -- and `mesh_encoder_tests` perturbs every residue byte and counts the
//     returns, which is the only way to tell a carried byte from a lucky zero.

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/codecs/mesh_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

// Where one table's payload lands in a header. Published because the encoder and the corpus oracle
// must agree on it; a harness that re-derived this would be measuring its own arithmetic.
struct MeshTablePlacement {
    std::string_view name;
    std::size_t      desc_offset{};
    std::size_t      payload_offset{};   // 0 when the table is empty and consumes nothing
    std::size_t      count{};
    std::size_t      stride{};
    std::size_t      align_floor{};
};

// The descriptor state LAW D1 makes real, plus the two words the decoder does not keep. `capacity`
// is NOT `count`: recomputing it changes the emitted `size` and corrupts the file.
struct MeshTableMeta {
    std::uint64_t size{};
    std::uint64_t capacity{};
    std::uint64_t count{};
    std::uint32_t alignment{};
    std::uint32_t word28{};     // unnamed; carried because a byte we do not model is a byte we
    std::uint64_t word32{};     // cannot re-author. Named by offset, not by a guess at meaning.
};

// The COMPLETE image of a mesh resource pair: everything a byte-exact re-emit needs.
struct MeshImage {
    MeshResource               resource;     // the mapped tables, as the shared decoder sees them
    std::vector<MeshTableMeta> tables;       // one per slot, in header order
    std::uint64_t              gpu_size{};

    // ── The residue: every header byte the model above does not determine ───────────────────────
    // Held as (offset, byte) pairs against the header, so the encoder NEVER writes them from a
    // guess and a caller cannot silently drop them. Empty is a legitimate state and means the file
    // is fully modelled.
    std::vector<std::pair<std::uint32_t, std::uint8_t>> header_residue;

    // ── Tables the shared decoder does not model, held as their own ROWS ───────────────────────
    //
    // ★★ THIS IS NOT PASSTHROUGH, AND THE DISTINCTION IS THE PROJECT'S OWN. A table here has a
    //    LOCKED layout -- its count comes from its descriptor and its stride from the engine's own
    //    allocation arithmetic -- and it round-trips; what is unproven is the SEMANTICS of its
    //    fields. That is exactly the `OpaqueBody` category (14 §2), not the forbidden "carry a
    //    resource we cannot decode" one.
    //
    // ★ AND IT IS NOT HYPOTHETICAL. `meshshadersets` (SGMeshShaderSet, 24 B) is populated on every
    //   stock file measured and `MeshResource` has no member for it: the shared decoder drops it
    //   deliberately, because the renderer reads the LEVEL's shaderset override instead. Dropping
    //   it is right for drawing and fatal for re-authoring, so it is modelled here as rows.
    std::vector<std::vector<std::uint8_t>> raw_tables;   // one per slot, in header order

    // ── The GPU stream, re-authored rather than carried ─────────────────────────────────────────
    // One entry per vertex buffer and per index buffer, holding that buffer's own bytes. The
    // encoder lays them out from the offsets the header declares, so a gap between buffers is
    // visible as residue rather than being invented.
    std::vector<std::vector<std::uint8_t>> vertex_streams;   // parallel to resource.vertex_buffers
    std::vector<std::vector<std::uint8_t>> index_streams;    // parallel to resource.index_buffers
    std::vector<std::pair<std::uint32_t, std::uint8_t>> gpu_residue;
};

// Reads the pair into a COMPLETE image. Delegates every mapped field to `MeshResourceReader` -- the
// one decoder -- and reads only what that decoder does not retain.
Result<MeshImage> decode_mesh_image(std::span<const std::uint8_t> header,
                                    std::span<const std::uint8_t> gpu);

// Re-emits both files from the image. Pure: no clock, no filesystem, no ambient input.
struct MeshBlobPair {
    std::vector<std::uint8_t> header;
    std::vector<std::uint8_t> gpu;
};
Result<MeshBlobPair> author_mesh_resource(const MeshImage&);

// ── The AUTHORED path: a Document mesh becomes an engine mesh ───────────────────────────────────
//
// ★★ EVERY CHOICE THIS MAKES IS A MEASUREMENT OF THE SHIPPED BUCKET, NOT A PREFERENCE. A
//    from-scratch mesh has to pick a vertex format, a stream layout, an index width, a LOD band and
//    a set of descriptor words; picking them from a struct comment is how a level ends up
//    structurally valid and invisible in game. `mesh_encoder_tests` section E censuses each one
//    over all 1,892 files and the numbers are quoted at each constant in the .cpp.
//
// ★ AN AUTHORED MESH CARRIES TWO RESIDUE WORDS AND NOTHING ELSE: +856 (mesh-row count) and +864
//   (-1, no CGLightMapResource), both fixed by the stock law rather than copied from anywhere.
//   The oracle re-decodes the emitted file and asserts the residue is exactly those bytes.
//
// ★ `MeshSubmesh::material` IS A ResourceId AND THE TABLE HOLDS CSymbol64 NAME HASHES -- two
//   different namespaces, and an earlier revision of this signature compared them directly. The
//   CALLER resolves each submesh's ResourceId to a row of `material_names` and passes the indices,
//   because only the caller holds the Document that can do it. Empty means "every submesh uses
//   row 0", which is the single-material case and not a guess.
// A model a CInstanceModelCR row draws is a dynamic instance, and the game keeps the two classes
// apart: none of the 102 models stock's CInstanceModelCR rows draw is drawn by a static-instance row
// (1,518), and the classes differ in four places on every model. CGInstancedModel::Load takes a
// dynamic model's shaderset from its own rows (a static one's from the level's static-instance
// table), so each row names a stock dynamic `shaderset` and `element`.
struct DynamicInstancing {
    std::uint64_t shaderset{};
    std::uint32_t element{};
};

// Stock carries at most 5 populated tiers (15 of 1,892 files; none has more).
inline constexpr std::size_t kMostLodTiers = 5;

// far1 past far0, as a fraction of far0: the median over the tier joins of the 305 imported-class (row flags
// 0x40821) multi-tier stock files that fade, 305 of the 420 imported-class ones. near1 == near0 on all of them.
inline constexpr float kLodFadeWidth = 0.0444f;

// One level of detail past the body's own, in the order of model::MeshBody::lod_tiers: its geometry and its
// submeshes' rows in the caller's material table.
struct LodBandBody {
    const model::MeshBody*         body{};
    std::span<const std::uint32_t> submesh_material_index;
};

// The geometry a mesh's levels of detail were made for: positions, indices and submesh ranges of the near mesh and of
// the other rows of its level. Stamped on each MeshLodBand when the bands are made; mesh_image_from_body leaves out the
// farther levels when the stamp no longer matches.
std::uint64_t lod_near_hash(const model::MeshBody& near, std::span<const model::MeshBody* const> near_rows = {});
// MeshLodBand::near_submesh for a band, from the import's material index of each submesh, near and band alike: a band
// submesh follows the near submesh drawing the same material, and one whose material the near level lacks stays its
// own. By material, never by place: the levels of one model may list their materials in any order.
std::vector<std::uint32_t> lod_band_material_follows(std::span<const int> near_materials, std::span<const int> band_materials);
// The parts of a near level the import split into rows (the mesh and its bands from 0 m) while the bands' stamp still
// matches them; 0 when the level is not split, or was edited since. An edit reaches the first part only.
std::size_t split_near_level_parts(const model::MeshBody& near, const std::function<const model::MeshBody*(ResourceId)>& mesh_of);
// One entry per draw mesh_image_from_body makes, in order: the near submesh whose shaderset row the draw uses. The near
// level's are its own; a band submesh takes the near one it follows, else one with its material, else the first.
std::vector<std::uint32_t> draw_row_sources(const model::MeshBody& near, const std::function<const model::MeshBody*(ResourceId)>& mesh_of);

// A mesh and the other rows of its level: its bands from 0 m (a tier spanning several mesh rows, as an import split past
// 65,535 vertices is). The export draws those rows whenever it draws the mesh, so the mesh collides as all of them.
struct JoinedMesh {
    std::vector<Vec3>          positions;
    std::vector<std::uint32_t> indices;
};
// Empty when the mesh has no bands from 0 m and collides alone. `mesh_of` resolves a band's mesh; a band it cannot
// resolve is left out (the export refuses that mesh, MESH.BODY.LOD_BANDS).
std::optional<JoinedMesh> near_level_joined(const model::MeshBody& near,
                                            const std::function<const model::MeshBody*(ResourceId)>& mesh_of);

// Each band is a mesh row with its own vertex and index buffer, numbered in row order, as on all 479 stock tiers that
// span several rows. Bands from 0 m are more rows of the near level and bands with equal distances share a level, so a
// level of an object over 65,535 vertices is one lodtiers row over several mesh rows (row_span 2 to 10 in stock).
// `material_rows`, parallel to `material_names`, names the row a dynamic model's draws of that material use; shaderset 0
// and materials past its end take `dynamic`.
Result<MeshImage> mesh_image_from_body(const model::MeshBody&,
                                       std::span<const std::uint64_t> material_names,
                                       std::span<const std::uint32_t> submesh_material_index,
                                       const DynamicInstancing* dynamic = nullptr,
                                       std::span<const LodBandBody> lod_bands = {},
                                       std::span<const DynamicInstancing> material_rows = {});

namespace detail {
// Must-fail lever for fw_models_lod_rows (models-lod-level-one-row): each level's lodtiers row spans one mesh row, so
// the other rows of a split level are never drawn. Production never sets it.
void set_lod_level_one_row_mutant(bool on) noexcept;
// Must-fail lever for fw_models_lod_rows_collide (models-near-collision-one-row): near_level_joined returns nothing, so
// only a split near level's first row collides. Production never sets it.
void set_near_level_collision_one_row_mutant(bool on) noexcept;
// Must-fail lever for fw_models_lod_material_placed (models-band-material-by-place): a band submesh follows the near
// submesh at its own place, whatever its material. Production never sets it.
void set_band_material_by_place_mutant(bool on) noexcept;
}  // namespace detail

// The table walk, exposed so the oracle can assert this file and `mesh_resource.cpp` agree.
Result<std::vector<MeshTablePlacement>> mesh_table_placements(std::span<const std::uint8_t> header);

// Every header byte offset the model above DETERMINES. The complement is the residue, and the
// oracle perturbs exactly that complement.
std::vector<std::uint8_t> mesh_header_coverage(std::span<const std::uint8_t> header);

// What CGInstancedModel::Load takes from a model header before it can draw: the lightmap it loads
// (+864, kModelNoLightMap for none), the material symbols it resolves, and the counts the level's
// static-instance row must agree with. Load indexes materials[] with each draw's material (render
// params +40) and each shaderset row's word 20 unchecked, so an index past the table refuses here.
// The per-model init after Load indexes the u64table (+800) by mesh and the shaderset instances by
// each draw's +44, both unchecked, so a short table or an out-of-range row refuses too. So does any
// unmodelled mesh-row or draw word holding a value no stock model carries there, a zero mesh hash,
// and vertex-format filler that is not stock's.
inline constexpr std::uint64_t kModelNoLightMap = ~std::uint64_t{0};

struct ModelLoadFacts {
    std::uint64_t              lightmap{};
    std::vector<std::uint64_t> materials;
    std::vector<std::uint32_t> shaderset_materials;   // per shaderset row, its index into `materials`
    std::size_t                draws{};
    std::size_t                shadersets{};
    std::vector<std::pair<std::uint64_t, std::uint32_t>> shaderset_rows;   // per row, its shaderset (+0) and element (+16)
    bool                       dynamic_instanced{};                        // header +880
};

Result<ModelLoadFacts> model_load_facts(std::span<const std::uint8_t> header);

// Every value the stock corpus carries in one unmodelled mesh-row (slot 0) or draw (slot 1) word.
struct StockRowWordSet {
    std::size_t                    slot{};
    std::size_t                    offset{};
    std::span<const std::uint32_t> values;   // ascending
};
std::span<const StockRowWordSet> stock_row_word_sets();

// Each vertex-format slot past the declared element count, on 3,879/3,879 stock vertex buffers.
inline constexpr std::uint64_t kVertexFormatFiller = 0xFFFFFFFFFFFFFF0Cull;

}  // namespace echo::codecs
