#pragma once

// The LEVEL-side shaderset link: which (shaderset asset, element) a submesh actually binds, and the
// texture each of that element's shader inputs resolves to. CPU-side, no graphics API, no path.
//
// ★★★ THE ENGINE DOES NOT READ THE MODEL'S OWN COPY WHEN THE LEVEL SUPPLIES ONE.
//     `CGInstancedModel::Load` takes `(name, elem)` from the LEVEL's
//     `CGStaticInstanceResource+192` table whenever `CGInstancedModel+40` is set, and reads
//     `SGMeshShaderSet+0` / `+16` only when it is not. The model's baked copy is the pre-cook
//     authoring value -- the engine's own error string for a mismatch is "You may need to build a
//     level that uses it" -- and it resolves for 271 of 5,173 rows. The level-side equivalent
//     resolves 6,283 / 6,283 (laws L-A..L-F).
//     ★ So `MeshDraw::shaderset_index` is an index into the LEVEL's table, never into the model's.
//
// ★★ AND THE MATERIAL IS NOT ALWAYS CONSULTED. `CGShaderSetInstance::InitShaderInputs`
//    binds `SShaderInputData.textureassetid` VERBATIM and looks the input name
//    up in the material's `+336` map only when the material's `flags & 0x200` is set AND the
//    record's `engineresource` is 0. With bit 9 clear there is no lookup and no fallback: the
//    shaderset IS the source of truth. 1,347 stock materials set the bit and 366 clear it.
//
// ★ WHERE THE BYTES COME FROM IS THE CALLER'S PROBLEM. Two of the three resources this needs are
//   keyed by asset hash and the third is keyed by the LEVEL, which the renderer must not know the
//   name of -- so the provider fetches it and the renderer never spells a level.

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/renderer/scene.hpp>

namespace echo::render {

// ── SShaderInputData, the 32-byte record, exactly as the engine's own serialiser names it ────────
// `uscale`/`vscale` at +24/+28 are named by that serialiser and
// read by nothing in any function looked at, so they are not carried here.
struct ShaderInput {
    u64 inputname{};        // +0   CSymbol64 -- the HLSL binding name's hash
    u64 textureassetid{};   // +8   CSymbol64 -- the shaderset's DEFAULT; 0xFFFF..FF == unbound
    u16 type{};             // +16
    u16 layer{};            // +18  0..3 -- and it agrees with the `layerN_` name families
    u8  engineresource{};   // +20  0 == "a material may override this by name"
    u16 slot{};             // +22  descriptor-table binding index; the shader's declaration order
    u8  stage{};            // which of the five per-stage tables held it (0=VS .. 4=PS)
};

struct ShaderSetElement {
    std::vector<ShaderInput> inputs;
};

// ── SGStaticInstancesData -- the LEVEL's own table ───────────────────────────────────────────────
// Layout from `SGStaticInstancesData::Inspect`; the `SAssetData`
// stride of 24 from `InspectTable<CMap<CSymbol64,SAssetData>>`.
struct StaticInstanceAsset {
    u64 model{};          // the CGInstancedModelResource asset this row describes
    u32 first{};          // its first row in the shaderset table
    u32 shader_count{};   // == that model's SGMeshShaderSet count (the engine hard-errors otherwise)
};

struct StaticInstances {
    std::vector<StaticInstanceAsset>   assets;       // the +0 CMap
    std::vector<std::pair<u64, u64>>   shadersets;   // the +192 CTable<CPair<CSymbol64,u64>>
    // The four tables this build walks past without interpreting. Their counts are carried because
    // the walk's closure depends on them and a silent zero would still close on a file that had
    // been read wrong.
    u64  instance_rows{};
    u64  instance_mesh_rows{};
    u64  asset_set_rows{};
    u64  symbol_map_rows{};
    // ★ TABLE 2 IS NO LONGER ONE OF THE UNINTERPRETED FOUR. Its rows are
    //   `{u64 key, u32 first_vertex @+8, u32 vertex_count @+12}` and they address the level's
    //   per-vertex LIGHTUV pool -- the `0xDD3FF9850E4EED35` sidecar, which is exactly
    //   `4 * lightmap_uv_vertices` bytes on 32/32 levels. `lightmap_uv_span_total` is the sum of
    //   the counts and EQUALS the maximum on 32/32, which is what says the spans tile the pool with
    //   no gap and no overlap rather than merely fitting inside it. Two numbers, because one of
    //   them alone cannot tell a tiling from a pile.
    u64  lightmap_uv_vertices{};     // max(first_vertex + vertex_count)
    u64  lightmap_uv_span_total{};   // sum(vertex_count)
    // ★ THE WALK LANDED EXACTLY ON EOF. Closure is not correctness, but a walk that does NOT close
    //   has certainly read something wrong, and every table below it is then addressed from a
    //   cursor that has already drifted.
    bool closed{};
    // ★ PUBLISHED, NOT ASSUMED: whether the CMap's keys are ascending as SIGNED int64 (the order
    //   the engine's own binary searches use) or as unsigned. This build never binary-searches the
    //   table -- it hashes the keys, where ordering cannot be got wrong -- so these two numbers are
    //   evidence about the format rather than a dependency of the lookup.
    u32  keys_signed_ascending{};
    u32  keys_unsigned_ascending{};
};

bool decode_static_instances(std::span<const u8> bytes, StaticInstances& out, std::string& error);

// CGShaderSetResourceWin10, the stream-0 (CPU) blob. Only the eleven per-element sub-tables are
// walked; the compiled DXBC in the mem block is not this build's business.
bool decode_shaderset(std::span<const u8> bytes, std::vector<ShaderSetElement>& out,
                      std::string& error);

// ── The byte seam ────────────────────────────────────────────────────────────────────────────────
struct ShaderSetProvider {
    virtual ~ShaderSetProvider() = default;
    // ★ THE LEVEL'S OWN FILE, FETCHED WITHOUT NAMING IT. `CGStaticInstanceResourceWin10\<level>.bin`
    //   is keyed by the level, not by an asset, and `no-identity-literals` scans this module.
    virtual bool fetch_level_static_instances(std::vector<u8>& out) = 0;
    // CGShaderSetResourceWin10\<asset>.bin. There IS a GPU sidecar for this type and it holds
    // nothing but zeroed handle slots, so it is not fetched.
    virtual bool fetch_shaderset(Symbol64 asset, std::vector<u8>& out) = 0;
};

// Resolves (model asset, shaderset index) -> the shaderset element the engine would bind.
// One decode per distinct shaderset asset, whoever asks.
class ShaderSetLink {
public:
    explicit ShaderSetLink(ShaderSetProvider* provider) noexcept : provider_(provider) {}

    // Reads the level table. False means the level's static-instance resource was absent or did not
    // decode, and every resolve() then answers null -- which is the material-only path, not a hole.
    bool open();

    bool ready() const noexcept { return ready_; }
    const StaticInstances& table() const noexcept { return table_; }

    // Null when this model places no static-instance row, when the index is outside the row's own
    // shader count, when the named shaderset is not in the corpus, or when the element index is
    // past that file's element count. Every one of those is counted below.
    const ShaderSetElement* resolve(u64 model_asset, u32 shaderset_index);
    // A (shaderset asset, element) pair named directly, as the level scene's +2888 rows name it.
    // Needs no level table; counted with resolve()'s shaderset and element misses.
    const ShaderSetElement* resolve_element(u64 shaderset, u32 element);
    // The (shaderset, element) resolve() would bind, without decoding or counting; false where it answers null
    // before the decode (no table, no row, index out of range).
    bool key_of(u64 model_asset, u32 shaderset_index, u64& shaderset, u32& element) const noexcept;
    // The level table holds a run for this model.
    bool places(u64 model_asset) const noexcept { return ready_ && by_model_.contains(model_asset); }

    u32 resolved() const noexcept { return resolved_; }
    u32 model_not_in_table() const noexcept { return model_missing_; }
    u32 index_out_of_range() const noexcept { return index_oor_; }
    // The model's own shader span reaches past the end of the level's table -- a level and a model
    // that were built apart. The engine's hard error for the same disagreement is
    // "Mismatched shader count for instanced model" (cginstancedmodel.cpp:42).
    u32 row_out_of_table() const noexcept { return row_out_of_table_; }
    u32 shaderset_absent() const noexcept { return ss_absent_; }
    u32 shaderset_failed() const noexcept { return ss_failed_; }
    u32 element_out_of_range() const noexcept { return elem_oor_; }
    u32 shadersets_decoded() const noexcept { return ss_decoded_; }

    const std::vector<Diagnostic>& diagnostics() const& noexcept { return diagnostics_; }
    std::vector<Diagnostic>        diagnostics() const&& { return diagnostics_; }

private:
    // Absent and undecodable are different answers and are counted apart: one is a corpus that does
    // not hold the asset, the other is this walk being wrong about a file that IS there.
    struct CachedShaderSet {
        std::vector<ShaderSetElement> elements;
        bool present{};
        bool decoded{};
    };
    const CachedShaderSet& cache_for(u64 asset);

    ShaderSetProvider*                                            provider_{};
    StaticInstances                                               table_;
    // ★ A HASH MAP, AND THAT IS THE POINT. The stock CMap is ordered by the SIGNED int64 value of
    //   its CSymbol64 keys, and these are rad_hash ids whose top bit is set about half the time --
    //   a std::lower_bound over u64 finds nothing on most of them, silently and while still
    //   round-tripping byte-exactly. Hashing has no ordering to get wrong.
    std::unordered_map<u64, StaticInstanceAsset>                  by_model_;
    std::unordered_map<u64, CachedShaderSet>                      shadersets_;
    std::vector<Diagnostic>                                       diagnostics_;
    bool ready_{};
    u32  resolved_{}, model_missing_{}, index_oor_{}, row_out_of_table_{};
    u32  ss_absent_{}, ss_failed_{}, elem_oor_{}, ss_decoded_{};
};

}  // namespace echo::render
