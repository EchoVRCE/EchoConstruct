#pragma once
// Blockout shapes (Add > Blockout): boxes, ramps, stairs and the like that the editor generates, so a map can be
// laid out without a modelling tool. A shape is an imported model in every way that matters: its mesh goes through
// place_imported_model (collision, materials, export) and its parameters ride on the import's record, so a changed
// size is reimport_model of a regenerated mesh, ONE undo entry that every placement follows.
#include <optional>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

enum class BlockoutShape : u8 { Box, Ramp, Stairs, Cylinder, Wedge, Floor, Arch, Count };

// Metres. The shape stands on its base: x is width, y height, z depth (a ramp or stairs climb towards +z), centred
// on x and z, with y = 0 at the bottom.
struct BlockoutParams {
    BlockoutShape shape{BlockoutShape::Box};
    Vec3          size{2.f, 2.f, 2.f};
    u32           steps{8};              // Stairs
    u32           segments{16};          // Cylinder sides, Arch curve
    f32           opening_width{1.2f};   // Arch: the gap between its legs
    f32           opening_height{1.6f};  // Arch: the gap's height at its centre, curve included
    bool operator==(const BlockoutParams&) const;   // Vec3 has no ==, so not defaulted
};

inline constexpr f32 kBlockoutMinSize = 0.05f;
inline constexpr f32 kBlockoutMaxSize = 512.f;
inline constexpr u32 kBlockoutMaxSteps = 64;
inline constexpr u32 kBlockoutMinSegments = 3;
inline constexpr u32 kBlockoutMaxSegments = 64;

std::string_view             blockout_shape_name(BlockoutShape);    // "box", "ramp", ...
std::string_view             blockout_shape_label(BlockoutShape);   // "Box", "Ramp", ...
std::optional<BlockoutShape> parse_blockout_shape(std::string_view);
BlockoutParams               default_blockout(BlockoutShape);
// Every value brought into range: sizes, step and segment counts, an arch opening that leaves legs and a lintel.
BlockoutParams clamp_blockout(BlockoutParams);
// Sizes and the arch opening rounded to multiples of `grid` (at least one), then clamped. grid <= 0 only clamps.
BlockoutParams snap_blockout(BlockoutParams, f32 grid);

// The shape's closed mesh: outward normals and counter-clockwise front faces, flat across each planar face and
// smooth around a curve, uv0 at one unit per metre, and lightmap UVs with one chart per face packed in [0,1] without
// overlaps. One submesh. The parameters are clamped first.
model::MeshBody blockout_mesh(const BlockoutParams&);
Aabb            blockout_bounds(const BlockoutParams&);

// "stairs,2,1.5,3,8,16,1.2,1.6": what the project's import record keeps. nullopt when the text does not parse.
std::string                   write_blockout_params(const BlockoutParams&);
std::optional<BlockoutParams> parse_blockout_params(std::string_view);

class EditorController;
// Add > Blockout: places a new blockout model at `at` the way File > Import Model places a file's (static, Block All
// collision, the import's default material), as ONE undo entry, and selects it.
Status add_blockout(EditorController&, const BlockoutParams&, const Trs& at);
// The same under a name of its own, in one plain colour (linear).
Status add_blockout(EditorController&, const BlockoutParams&, const Trs& at, const std::string& name, const Rgb& colour);
struct PlacedBlockout {
    std::string    name;     // the import record's name ("blockout_box_2")
    BlockoutParams params;   // what the object's geometry was made from
};
// The blockout an object draws; nullopt for anything else.
std::optional<PlacedBlockout> blockout_of(const EditorController&, ActorId);
bool                          is_blockout(const EditorController&, const model::Actor&);
// Regenerates blockout `name` from `params` through reimport_model: ONE undo entry that every placement follows, its
// materials, collision and poses kept. Parameters that make the geometry it has already change nothing.
Status set_blockout(EditorController&, std::string_view name, const BlockoutParams&);

}  // namespace echo::ui
