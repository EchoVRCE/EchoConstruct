#pragma once

// CGParticleEffectResourceWin10 and its GPU half CGParticleEffectResourceWin10GPU: decode, encode and
// emitter composition.
//
// The CPU file is a root struct followed by its tables, streamed depth first in field order:
//   +0    seven RadTableDesc (56 B each): D0 emitters, D1 graphs, D2 textures, D3 meshes, D4 inputs,
//         D5 records, D6 curves
//   +392  48 B of inline root fields: +24 u32 (meaning unknown), +28 u32 the CPU file's size,
//         +32 u64 the GPU half's size
//   +440  the D0 rows, then each emitter's children, then the D1..D6 rows (each D6 row's child table
//         right after the D6 rows, row by row)
// An emitter row (456 B) holds a CMemBlock at +16 and child tables at +48 +104 +160 +216 +272 +328.
// A D6 row (112 B) holds a table of 28-B points at +0. Tables align to max(desc.alignment, 8), the
// 28-B points to 4; an empty table takes no alignment; a CMemBlock payload is unaligned.
//
// The GPU half is one 32-B record per renderer row (the 248-B table at emitter +160), in emitter order.

#include <array>
#include <span>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// Must-fail switch: decode as if the 48-B root fields did not exist.
inline bool g_mutant_effect_no_root_fields = false;

constexpr u32 kEffectRootBytes = 440;
constexpr u32 kEffectRootFieldsAt = 392;
constexpr u32 kEmitterRowBytes = 456;
constexpr u32 kCurveRowBytes = 112;
constexpr u32 kCurvePointBytes = 28;
constexpr u32 kRendererRowBytes = 248;
constexpr u32 kEffectGpuRecordBytes = 32;

struct FxTableState {             // descriptor state that is not derived from the rows
    u32 alignment{};
    u64 grow_chunk{};
    u64 capacity{};
};

struct FxTable {
    FxTableState state;
    u32 stride{};
    std::vector<u8> rows;         // count * stride bytes
    u64 count() const noexcept { return stride ? rows.size() / stride : 0; }
};

struct FxBlob {                   // a CMemBlock
    u32 alignment{};
    std::vector<u8> bytes;
};

enum class EmitterChild : u8 { Rows176, Rows64, Renderers, MeshLinks, Rows120, Rows16 };
constexpr std::array<u32, 6> kEmitterChildAt{48, 104, 160, 216, 272, 328};
constexpr std::array<u32, 6> kEmitterChildStride{176, 64, kRendererRowBytes, 40, 120, 16};
constexpr u32 kEmitterBlobAt = 16;

struct FxEmitter {
    std::array<u8, kEmitterRowBytes> row{};   // the descriptor slots are rewritten from the members on encode
    FxBlob blob;                               // +16, half-float data of unknown meaning
    std::array<FxTable, 6> children;           // indexed by EmitterChild
    const FxTable& child(EmitterChild c) const { return children[static_cast<u8>(c)]; }
    FxTable& child(EmitterChild c) { return children[static_cast<u8>(c)]; }
};

struct FxCurve {
    std::array<u8, kCurveRowBytes> row{};     // the +0 descriptor is rewritten from `points` on encode
    FxTable points;                            // 28-B rows
};

using EffectGpuRecord = std::array<u8, kEffectGpuRecordBytes>;

enum class EffectTable : u8 { Graphs, Textures, Meshes, Inputs, Records };   // D1..D5

struct ParticleEffect {
    std::array<u8, 48> root_fields{};          // +392; the two size fields are rewritten on encode
    FxTableState emitter_table;
    std::vector<FxEmitter> emitters;           // D0
    std::array<FxTable, 5> tables;             // D1..D5, indexed by EffectTable
    FxTableState curve_table;
    std::vector<FxCurve> curves;               // D6
    std::vector<EffectGpuRecord> gpu;          // one per renderer row, emitter order
    const FxTable& table(EffectTable t) const { return tables[static_cast<u8>(t)]; }
    FxTable& table(EffectTable t) { return tables[static_cast<u8>(t)]; }
};

// Refusals: PARTICLE.CODEC.DESC (a descriptor that is not one, or a stride the schema does not have),
// PARTICLE.CODEC.TRUNCATED, PARTICLE.CODEC.PAD_NONZERO, PARTICLE.CODEC.UNCLOSED (bytes left after the
// walk), PARTICLE.CODEC.SIZE_FIELD (a root size field that disagrees with the file), PARTICLE.CODEC.GPU
// (a GPU half that is not 32 B per renderer row).
Result<ParticleEffect> decode_particle_effect(std::span<const u8> cpu, std::span<const u8> gpu);

std::pair<std::vector<u8>, std::vector<u8>> encode_particle_effect(const ParticleEffect& effect);

// Index fields that point into the effect's own D1..D5, each pinned by the corpus census
// (particle_effect_codec_tests): composition shifts these and only these.
struct FxIndexField {
    enum class Owner : u8 { Emitter, Renderer, MeshLink, Record } owner;
    u32 at;
    u32 slots;                    // consecutive u32 slots; 0xFFFFFFFF = none
    EffectTable target;
};
std::span<const FxIndexField> effect_index_fields();

// How many rows of each of D1..D5 some known index field reaches.
std::array<u64, 5> effect_rows_referenced(const ParticleEffect& effect);

// One emitter with its renderers' GPU records, still indexing its source's D1..D5.
struct EmitterPart {
    FxEmitter emitter;
    std::vector<EffectGpuRecord> gpu;
};
EmitterPart extract_emitter(const ParticleEffect& effect, u32 emitter);   // empty when out of range

struct EmitterPick {
    const ParticleEffect* source{};
    u32 emitter{};
};

// A new effect holding the picked emitters in order. Every distinct source contributes its whole D1..D6
// once, in first-pick order; the first source's root fields are kept. A later source's index fields are
// shifted by the rows before it. Refusals: PARTICLE.PART.EMPTY, PARTICLE.PART.INDEX (no such emitter),
// PARTICLE.PART.REFS_UNMODELLED (a later source has rows in a table that no known index field reaches,
// so some reference to them would not be shifted).
Result<ParticleEffect> compose_effect(std::span<const EmitterPick> picks);

// `into` with emitter `emitter` of `from` inserted before position `at` (at = emitter count appends);
// compose_effect over the resulting pick list, so at = 0 makes `from` the first source.
Result<ParticleEffect> insert_emitter(const ParticleEffect& into, const ParticleEffect& from, u32 emitter, u32 at);

}  // namespace echo::codecs
