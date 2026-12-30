#pragma once
// What a Quest material shader shows for a slot or a constant the PC material says nothing about, so a stand-in never
// shows a picture or a colour of the stock material it was copied from.
#include <array>
#include <optional>
#include <utility>
#include <vector>

#include <echo/codecs/material_convert.hpp>
#include <echo_contracts.hpp>

namespace echo::quest {

enum class PictureKind : u8 { Other, Colour, Glow, Mask };   // Mask: where its layer covers the ones below
struct PictureSlot {
    u64         neutral{};   // the stock Quest texture that adds nothing in this slot
    u32         layer{};
    PictureKind kind{};
};
// By shader input name; nothing for a name no Quest stock shader family uses.
std::optional<PictureSlot> picture_slot(u64 input);

// The value that leaves the PC picture as it is: a white tint, no scroll, no fade with distance, no rim.
std::optional<f32> neutral_constant(u64 property);

// What a PC shader does to a picture before it shows it, which most combat shaders hold as compiled numbers.
struct PictureConstants {
    u64                shaderset{}, input{};   // the PC row's set and the picture's input there
    u32                element{};
    std::array<f32, 3> look{};    // a tint; for a mask its fade, height scale and height offset
    std::array<f32, 2> scale{};
    f32                scroll{};
    std::array<f32, 3> fill{};    // a mask whose layer has no colour picture: the layer's plain colour, else 0
};
// Null when the shader shows the picture as it is, or takes the numbers from the material.
const PictureConstants* picture_constants(const codecs::ShadersetRowKey& pc_row, u64 input);
// The same as Quest material properties, for the Quest input that shows the picture.
std::vector<std::pair<u64, std::array<f32, 3>>> slot_properties(u64 quest_input, const PictureConstants&);

enum class BlendLook : u8 { Opaque, Adds, Covers, AddsAndFilters };
BlendLook blend_look(u16 blend_mode) noexcept;

// How a material is drawn: its pass (EMaterialType) and how it mixes with what is behind it (EBlendMode).
struct DrawState {
    u16  material_type{}, blend_mode{};
    bool operator==(const DrawState&) const = default;
};
enum class Surface : u8 { Solid, Cutout, SeeThrough };
Surface surface_of(DrawState) noexcept;
// The state a stand-in gets: the PC one as far as Quest draws that pass and the shader of the Quest material `shader`
// writes what the blend needs. `coloured`: the PC material shows a base colour picture.
DrawState stand_in_state(DrawState pc, DrawState shader, bool coloured) noexcept;

}  // namespace echo::quest
