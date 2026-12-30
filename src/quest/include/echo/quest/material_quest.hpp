#pragma once

// QUEST-Q6: CGMaterialResourceAndroid written from the PC material and the Quest shadersets.
//
// Measured on the 643 twins: every Quest material is the PC material with its constant blob
// re-laid out. Each property keeps its key, size, colour space and bytes, and only its offset moves.
// The PC blob follows HLSL cbuffer packing (a member may pack into the tail of the struct before it);
// the Quest shaders pad every struct to 16 bytes. The Quest offsets therefore come from the Quest
// shaders' own SGMaterialParams reflection, keyed by rad_hash of the member path ("emissive.tint").
//
// Isolation (audit A6): the inputs are the PC material and Quest SHADERSET streams only. Nothing
// here reads a Quest material, and the directory loader refuses a material bucket.

#include <cstdint>
#include <filesystem>
#include <span>
#include <utility>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::quest {

class QuestSource;

// One Quest shader's SGMaterialParams block, flattened to leaves: (rad_hash(path), byte offset),
// sorted by key. `pc` holds each leaf's offset under HLSL cbuffer packing, parallel to `members`;
// it is empty when a member's type has no packing rule here.
struct QuestMaterialLayout {
    std::vector<std::pair<u64, u32>> members;
    std::vector<u32>                 pc;
    const u32*     find(u64 key) const noexcept;
    std::ptrdiff_t slot(u64 key) const noexcept;   // index into members, -1 when absent
};

struct QuestMaterialLayouts {
    std::vector<QuestMaterialLayout> layouts;   // distinct, in the order first seen
};

// Adds the SGMaterialParams layout of every SPIR-V module in one CGShaderSetResource GPU stream.
// Returns the number of modules that carried the block; malformed modules are skipped.
std::size_t add_shaderset_layouts(QuestMaterialLayouts&, std::span<const u8> shaderset_gpu);

// Every *.bin in a directory of Quest shaderset GPU streams. Refuses QUEST.MATERIAL.ISOLATION when the
// path names a material bucket: the transform must never learn from the files it is graded against.
Result<QuestMaterialLayouts> load_quest_material_layouts(const std::filesystem::path& shaderset_gpu_dir);

// Every CGShaderSetResource gpu stream in a Quest source: the layouts a Quest import reads its materials by.
QuestMaterialLayouts load_quest_material_layouts(const QuestSource&);

// Each switch is one rule of the transform; the tests turn them off one at a time.
struct QuestMaterialRules {
    bool relayout = true;        // properties move to the Quest offsets
    bool shift_carry = true;     // a key no Quest shader names keeps the shift of the key before it
    bool fewest_extras = true;   // among equally covering layouts, the one declaring the fewest others
    bool blob_end = true;        // the blob ends at the last property's end (not rounded to 16)
    bool capacity_delta = true;  // capacity grows by the same bytes as the blob
};

struct QuestMaterial {
    std::vector<u8> bytes;
    std::size_t     layout = 0;          // index into QuestMaterialLayouts::layouts
    std::size_t     keys_named = 0;      // properties the chosen Quest layout names
    std::size_t     keys_total = 0;
};

// Refusals: QUEST.MATERIAL.DECODE (not a PC material), QUEST.MATERIAL.NO_LAYOUT (no Quest shader
// names any of its properties, i.e. its shaderset is absent on Quest).
Result<QuestMaterial> transform_material(std::span<const u8> pc_material, const QuestMaterialLayouts&,
                                         const QuestMaterialRules& rules = {});

// The inverse (QUEST_IMPORT_DESIGN §6 F6, QI2a): a Quest material back to the PC layout. The Quest layout
// is the one whose offsets the material's own properties sit at; each property moves to its HLSL offset,
// and the other switches mirror the forward rules. `relayout` off keeps the Quest offsets.
// Refusals: QUEST.MATERIAL.DECODE, QUEST.MATERIAL.NO_LAYOUT (no Quest layout places its properties).
Result<QuestMaterial> inverse_material(std::span<const u8> quest_material, const QuestMaterialLayouts&,
                                       const QuestMaterialRules& rules = {});

}  // namespace echo::quest
