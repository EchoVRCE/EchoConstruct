#pragma once

// Where a trigger zone's shapes stand in the world. The game takes the boxes and spheres of CEventCR, CR15KillVolCR and
// CCheckpointCR as world places and never applies the object's own (our notes 2.2), so the export, the
// server file and the view all carry them from the zone's reference: the pose its object had when the numbers were right.

#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

bool is_zone_system(CsNameHash system) noexcept;

// component_flags 0x200 hangs the volume on the object in the game. Its frame is not known, so it is never carried.
bool zone_hangs_on_object(const model::ComponentInstance&);

// The stored reference (registry::kFieldZoneReference). The identity: the shapes are relative to their object.
std::optional<Trs> stored_zone_reference(const model::ComponentInstance&);
model::FieldValue  zone_reference_value(const Trs&);
void               store_zone_reference(model::ComponentInstance&, const Trs&);
void               drop_zone_reference(std::vector<std::pair<FieldId, model::FieldValue>>& fields);

// Gives every zone among an entering object's rows that has no reference yet the pose its rows were copied at.
void store_copied_zone_references(std::span<model::ComponentInstance> rows);

// The stored reference, else the object's import pose, else where it stands (a zone of an older project, which exports as
// it did). `import_pose`: null when the level did not ship the object.
Trs zone_reference(const Trs* import_pose, const model::Actor&, const model::ComponentInstance&);

// The same for the map view and its handles, which draw a zone with 0x200 around its object.
Trs zone_view_reference(const Trs* import_pose, const model::Actor&, const model::ComponentInstance&);
// The frame in which a shape's place relative to its object is dragged.
Trs zone_drag_frame(const Trs& ref, const Trs& now);

// A shape stored at `ref`, in the world when its object stands at `now`; and its place relative to the object. A box that
// an uneven scale would skew becomes the smallest box around it that turns with the object (`exact` is then false).
Obb  zone_box_world(const Trs& ref, const Trs& now, const Obb& stored, bool* exact = nullptr);
f32  zone_radius_world(const Trs& ref, const Trs& now, f32 stored);
Obb  zone_box_on_object(const Trs& ref, const Obb& stored);
Obb  zone_box_from_object(const Trs& ref, const Obb& on_object);

// Rewrites one zone record's shapes to the world. An object that has not moved keeps its record bit for bit.
void carry_zone_shapes(CsNameHash system, const Trs& ref, const Trs& now,
                       std::vector<std::pair<FieldId, model::FieldValue>>& fields);

// Zones of a project saved before references were stored, with the reference each one gets.
struct UnmarkedZone {
    ActorId      actor{};
    ActorNameHash nodeid{};
    CsNameHash   system{};
    Symbol64     instance{};
    Trs          reference;
    bool         unsure{};   // the maker moved its centre: world numbers or relative ones, the project does not say. Exports as before
};
std::vector<UnmarkedZone> unmarked_zones(const model::Document&, const std::unordered_map<u64, Trs>& import_poses);

// Those zones with their reference stored, for the repair on opening a project. An unsure zone's is stored with a
// question, which stays in the project, a recovered autosave included, until its maker answers it.
struct MarkedZone {
    ActorId                  actor{};
    model::ComponentInstance zone;
    bool                     moves{};    // the game had it elsewhere than it is with this reference
    bool                     unsure{};
};
std::vector<MarkedZone> older_zones_marked(const model::Document&);
bool zone_is_unsure(const model::ComponentInstance&);

}  // namespace echo::codecs
