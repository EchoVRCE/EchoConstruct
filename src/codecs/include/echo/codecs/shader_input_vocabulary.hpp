#pragma once

// The shader-input names this project can spell, generated from the grammar and hashed once. The
// renderer's base-colour pick and the bake's element textures both classify through this, so the
// preview and the bake cannot disagree about what a shaderset input is.

#include <echo/foundation/primitives.hpp>

namespace echo::codecs {

enum class ShaderInputRole : u8 {
    // No name this project can spell hashes to this value. The texture is then the only evidence
    // there is, and a pick made this way is reported rather than counted as if a name had been read.
    Unrecovered = 0,
    BaseColour,      // the surface albedo the one opaque pass samples
    NotBaseColour,   // recovered, and some other role: normal, specular, emissive, opacity, mask...
};

struct ShaderInputName {
    ShaderInputRole role{};
    u16             layer{};
    bool            layer_indexed{};
    bool            emissive{};   // an unqualified `emissive_map`: the surface's own glow
    bool operator==(const ShaderInputName&) const = default;
};

// ★ DOUBLE THE OBSERVED MAXIMUM. The record's own `layer` field is 0..3 over all 46,531 records and
//   the highest index any recovered NAME carries is 3. Generating to 7 costs 96 more hashes and
//   closes `layer4_`..`layer7_` before anyone authors one; a bound record above 7 is counted by
//   `inputs_layer_above_vocabulary` rather than silently landing in the unrecovered pile.
inline constexpr u32 kShaderInputMaxLayer = 7;

// Hash-exact. `name` is `SShaderInputData.inputname` verbatim; an unknown name is Unrecovered.
ShaderInputName classify_shader_input_name(u64 name) noexcept;

// Published so a test can assert the vocabulary's size and that no two constructed names share a hash.
u32 shader_input_vocabulary_size() noexcept;
u32 shader_input_vocabulary_collisions() noexcept;

}  // namespace echo::codecs
