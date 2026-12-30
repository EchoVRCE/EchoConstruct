#pragma once
// PARTICLES §3.7 (A1): a ParticleEffectEditBody lowered over its stock effect's bytes. Every patch is same-size and
// lands at the table start the effect catalog located (P2's table_offset, kept in the body as `located`), so the
// result is the stock file with only the swapped keys and the edited D4 rows changed.
#include <echo_contracts.hpp>

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::codecs {

inline constexpr std::string_view kEffectType      = "CGParticleEffectResourceWin10";
inline constexpr std::string_view kEffectGraphType = "CGParticleGraphResourceWin10";
inline constexpr u64              kEffectGpuType   = 0x0BE45C22FA8C2D3Full;   // CGParticleEffectResourceWin10GPU (the corpus folder)

enum class EffectEditTable : u8 { Graphs, Textures, Meshes, Inputs };   // D1..D4, the order of `located`

// Where row `row` of table `t` starts in `cpu`, and its stride from the root descriptor. Nullopt when the table was
// not located, or the row or the stride falls outside the file.
struct EffectRowAt { u64 at{}; u32 stride{}; };
std::optional<EffectRowAt> effect_row_at(std::span<const u8> cpu, const std::array<u32, 4>& located, EffectEditTable t, u32 row);

// A graph's reflected layout: per kernel container (DXBC), its root signature (RTS0) and resource bindings (PSV0).
// Empty when the two graphs bind alike; otherwise one line per difference.
std::vector<std::string> graph_layout_differences(std::span<const u8> from, std::span<const u8> to);

// The stock graph file for a key; false when absent.
using EffectGraphFetch = std::function<bool(u64 graph, std::vector<u8>& out)>;

// Refusals:
//   PARTICLE.EDIT.BASE_CHANGED              `base_sha_now` (sha256(cpu || gpu), from the caller) differs from the body's
//   PARTICLE.EDIT.TABLE_UNVERIFIED          a D1/D2 swap into a table that was not located
//   PARTICLE.EDIT.D4_UNVERIFIED             a default patch while D4 was not located
//   PARTICLE.EDIT.ROW_RANGE                 a swap row past the table
//   PARTICLE.EDIT.INPUT_UNKNOWN             a default whose name the effect's D4 does not hold, or of another type
//   PARTICLE.EDIT.GRAPH_INCOMPATIBLE        a graph swap whose reflected layout differs (the differences listed)
//   PARTICLE.EDIT.GRAPH_MISSING             a graph the fetch cannot read
//   PARTICLE.EDIT.GPU_HALF_TEXTURE_BOUND    a texture swap on an effect with a GPU half (FACTS j open: it may encode
//                                           the texture's sprite outlines, so copying it verbatim is not known safe)
//   PARTICLE.EDIT.COMPOSE_UNAVAILABLE       `emitters` set: composition (A2) waits for the effect codec
Result<std::vector<u8>> patch_effect_cpu(const model::ParticleEffectEditBody&, std::span<const u8> cpu, const EffectGraphFetch&);
Result<std::pair<std::vector<u8>, std::vector<u8>>> lower_particle_effect_edit(const model::ParticleEffectEditBody&, std::span<const u8> cpu,
                                                                                std::span<const u8> gpu, const std::array<u8, 32>& base_sha_now,
                                                                                const EffectGraphFetch&);

// Test-only mutants (one per check, each must turn its check red).
inline bool g_mutant_fx_edit_walk_offset = false;   // patch rows 48 B (the walk's measured shortfall) before the located start
inline bool g_mutant_fx_edit_skip_layout = false;   // a graph swap skips the reflected-layout comparison

}  // namespace echo::codecs
