#pragma once
// Viewport handle geometry (WEEK_PLAN_1016 s2.2), testable without a viewport.
#include <echo_contracts.hpp>
#include <optional>

namespace echo::ui::inspect {

struct Ray { Vec3 origin; Vec3 dir; };   // world space, dir normalised

enum class BoxPart : u8 { None, Centre, Face, Ring };
struct BoxHit {
    BoxPart part = BoxPart::None;
    u8      axis = 0;          // 0 x, 1 y, 2 z (Face, Ring)
    bool    negative = false;  // the face on the negative side of `axis`
    f32     distance = 0.f;    // along the ray
};

// The nearest grab target of a box handle: centre, a face's handle, or a rotation ring of `ring_radius`.
BoxHit              hit_box(const Ray&, const Obb&, f32 handle_radius, f32 ring_radius);
// Where the ray meets the drag plane; nullopt when it runs parallel to it or points away.
std::optional<Vec3> drag_plane_point(const Ray&, const Vec3& plane_point, const Vec3& plane_normal);
Vec3                world_to_local(const Trs& frame, const Vec3& world);
Vec3                local_to_world(const Trs& frame, const Vec3& local);
Trs                 shifted(const Trs& at, const Vec3& by);   // moved by metres along its own axes, whatever its scale

// appended (B4a)
Vec3 rotate(const Quat&, const Vec3&);
// A ring's plane as two of `basis`'s local axes (0 x, 1 y, 2 z): cos runs along `cos_axis`, sin along `sin_axis`.
struct RingPlane { int cos_axis; int sin_axis; };
// The rotate handle's ring around local `normal_axis`: (z, y), (x, z) and (y, x), as draw_ring always drew them.
constexpr RingPlane ring_plane_around(int normal_axis) { return {(normal_axis + 2) % 3, (normal_axis + 1) % 3}; }
// The audio range rings: (x, y), (x, z) and (y, z) with cos on the first axis, as the audio rings always drew them.
inline constexpr RingPlane kAudioRingPlanes[3] = {{0, 1}, {0, 2}, {1, 2}};
// Point `segment` of `segments` on the circle of `radius` around `centre` in `plane`.
Vec3 ring_point(const Vec3& centre, const Quat& basis, f32 radius, RingPlane plane, int segment, int segments);
Quat quat_mul(const Quat& a, const Quat& b);              // b applied first, then a
Quat quat_axis_angle(const Vec3& unit_axis, f32 radians);
f32  snap(f32 value, f32 step);                           // step <= 0: unchanged
// Distance from the ray's line to `point`, and the ray parameter of the closest approach.
f32  ray_point_distance(const Ray&, const Vec3& point, f32* along = nullptr);

// A box as stored: centre and orientation in its frame's space, half extents in its own axes.
struct BoxValue { Vec3 centre; Quat rot; Vec3 half; };
Obb      box_world(const BoxValue&, const Trs& frame);
// Half sizes raised to 2 * handle_radius: a thin or zero-size box keeps its face handles grabbable, off its centre.
Obb      box_handle_extent(const Obb&, f32 handle_radius);
f32      box_ring_radius(const Obb&);
// The box after dragging `grab` from where `press` met it to where `now` does. A face moves alone (the opposite face
// stays), the centre moves the box, a ring turns it about its own axis. grid/angle_deg <= 0: no snapping.
BoxValue drag_box(const BoxValue& start, const Trs& frame, const BoxHit& grab, const Ray& press, const Ray& now,
                  f32 grid, f32 angle_deg);
// A point dragged on the camera-facing plane through `start`.
Vec3     drag_point(const Vec3& start, const Ray& press, const Ray& now, f32 grid);

// Who owns a left press in the viewport: the transform gizmo, then a handle, then the viewport (a click picks, a
// drag box-selects).
enum class PressTarget : u8 { None, Gizmo, Handle, Viewport };
PressTarget resolve_press(bool pressed, bool gizmo_hot, bool handle_hovered);
// For must-fail mutants only: off, a press over a hovered handle goes to the viewport's box select.
void        set_handle_priority_guard(bool on);

}  // namespace echo::ui::inspect
