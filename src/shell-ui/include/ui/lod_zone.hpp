#pragma once
// F2: a detail zone's (CComponentLODZoneCR) level shapes. Each "shapes" row names a level-owned shape by its key or
// its map1 key; the shape's geometry is the stored scene's SShapeLists row, written by
// EditorController::set_level_shape_row.

#include <echo_contracts.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/document.hpp>
#include <optional>
#include <span>
#include <vector>

namespace echo::ui {

// The "shapes" rows' names in row order; empty when the table does not read.
std::vector<u64> lod_zone_shape_names(const model::ComponentInstance&);
// The shape a zone row names: the shape keyed `name`, else the first whose map1 key is `name`; nullptr when none.
const codecs::ShapeRef* lod_zone_shape(const codecs::ShapeSet&, u64 name);

// SShapeLists rows: box (array 3) centre @0, orientation @12, half extents @28; sphere (array 2) centre @0,
// radius @12. nullopt for another array or a short row.
constexpr u8 kZoneSphereArray = 2;
constexpr u8 kZoneBoxArray = 3;
struct ZoneSphere { Vec3 centre; f32 radius; };
std::optional<Obb>        zone_box_of(u8 array, std::span<const u8> row);
std::optional<ZoneSphere> zone_sphere_of(u8 array, std::span<const u8> row);
// `stored` with the box or sphere written over it; every other byte kept.
std::vector<u8> zone_box_row(std::span<const u8> stored, const Obb&);
std::vector<u8> zone_sphere_row(std::span<const u8> stored, const ZoneSphere&);

// For must-fail mutants only (inspect_tests --mutant). Off:
void set_lod_zone_stem_guard(bool on);           // the gizmo model ranks the zone stem after the script stems
void set_lod_zone_owner_guard(bool on);          // a zone's shapes stay an anonymous shape group
void set_lod_zone_handle_write_guard(bool on);   // a released zone handle drag writes nothing
void set_lod_zone_field_write_guard(bool on);    // a committed centre or size field writes nothing
bool lod_zone_stem_guard();
bool lod_zone_owner_guard();
bool lod_zone_handle_write_guard();
bool lod_zone_field_write_guard();

}  // namespace echo::ui
