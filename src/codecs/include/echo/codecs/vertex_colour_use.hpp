#pragma once
// Whether a shaderset row's pixel shader reads COLOR, and what its vertex shader reads (MATERIALS_SPLITTER §8,
// spike X1, audit R2-1). FROZEN by packet P0; packet P4 implements it. Until P4 lands it refuses with "not built".

#include <echo/codecs/mesh_resource.hpp>
#include <echo_contracts.hpp>

#include <span>
#include <vector>

namespace echo::codecs {

enum class ColourUse : u8 { None, Emissive, Albedo, Both, Unknown };
ColourUse row_colour_use(std::span<const u8> shaderset_bytes, u32 element);

// One element of a row's VS input signature (ISG1), in mesh-vertex terms so it can be matched against a draw's
// vertex elements by usage, index and format class.
enum class InputFormatClass : u8 { Float, Uint, Sint };
struct VertexInputElement {
    MeshUsage        usage{};
    u8               usage_index{};
    u8               components{};   // from the signature's DECLARED mask (highest bit + 1); ISG1's read mask is 0 on every stock input (MAT_P4)
    InputFormatClass format{InputFormatClass::Float};
    bool operator==(const VertexInputElement&) const = default;
};
Result<std::vector<VertexInputElement>> vs_input_signature(std::span<const u8> shaderset_bytes, u32 element);

}  // namespace echo::codecs
