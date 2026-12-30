#pragma once

// UI_GIZMOS U4 (design §8.6): an Override canvas's RT drawn on the meshes its receiver puts it on.
//
// The game's route, read from echovr.exe:
//   - CCanvasUICS finds the actor's CTextureOverrideCS row by name: the row's `texture`
//     symbol, or, when `model` is set, rad_hash(hex(model)) seeded with `texture`;
//   - that row's callback walks every material of the model instance and
//     sets the canvas RT on each texture input whose input name OR bound texture asset equals `texture`
//     (texture type 4).
// So `texture` names the placeholder texture asset the receiver's material binds, in whatever slot binds it:
// on arena that is layer0_emissive_map for 7 of the 9 placeholders. The preview asks at the base-colour and
// emissive binds, and the RT replaces a batch's texture there when (placement, asset) is a receiver's.

#include <echo/renderer/preview.hpp>

namespace echo::render {

struct CanvasBindStats {
    u64 matched{};    // binds whose (placement, texture) is a receiver's
    u64 remapped{};   // ... that drew the canvas RT, its plate or the neutral surface
    u64 unready{};    // ... of those, on the neutral surface: the canvas has neither RT nor plate yet
    u64 split{};      // batch draws cut into runs: the batch's drawn placements want different canvases, or some none
    u64 world_drawn{};   // Free canvases (header mode 3 or 4) drawn as world quads
    u64 curve_drawn{};   // CR15PointerMeshCR strips drawn (one per draw, whatever its plane count)
};

// One plane of a CR15PointerMeshCR strip: the unit square onto the world, and the canvas u range it shows.
struct CanvasCurveSegment {
    Mat4 uv_to_world{};
    f32  u0{}, u1{};
};
// The strip CR15PointerMeshCS builds in `world`: `planes` flat planes on an arc whose chord is
// the width, its ends at z = 0 and its middle bowed to -z, so the concave, readable side faces +z. The pivot, a uv
// point, sits at the origin. A zero arc is one flat plane.
std::vector<CanvasCurveSegment> canvas_curve_segments(const CanvasCurve&, const Mat4& world);

// A Free World canvas as the last frame placed it: corners at canvas uv (0,0) (1,0) (1,1) (0,1).
struct CanvasWorldQuad {
    u32  draw{};          // index into CanvasSet::draws
    Vec3 corners[4]{};
    bool drawn{};         // its RT was ready and the quad was drawn
};

class CanvasBind {
public:
    virtual ~CanvasBind() = default;
    virtual const CanvasBindStats& stats() const noexcept = 0;
    virtual void                   reset_stats() noexcept = 0;
    virtual u32                    receivers() const noexcept = 0;   // distinct (placement, texture) keys
    // The receiver placements whose own batches bind their key's texture in a slot the preview replaces
    // (MaterialScene::canvas_slots), so the canvas shows on their mesh. Sorted; computed once per set_canvases.
    virtual std::span<const u32>   shown_placements() const noexcept = 0;
    virtual std::span<const CanvasWorldQuad> world_quads() const noexcept = 0;
};

CanvasBind* canvas_bind_of(PreviewRenderer&);

}  // namespace echo::render
