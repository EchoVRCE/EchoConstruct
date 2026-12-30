#pragma once

// Where the D3D12 preview's bake seams go (BAKE design 7, "file ownership"). preview_d3d12.cpp only
// forwards to these, so each Wave-B packet owns its own .cpp and none edits the preview. Until a
// packet lands its route refuses with BAKE.UNBUILT naming it; nothing substitutes a value.

#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <echo/renderer/bake.hpp>
#include <echo/renderer/preview.hpp>

namespace echo::render {

std::vector<Diagnostic> bake_unbuilt(std::string_view what, std::string_view packet);

// One face of a cube capture: the preview draws its static scene through `view_proj` from `eye` into a
// size x size target and returns the tonemap resolve's input (RGBA16F, top row first).
struct HdrFace { std::vector<u16> texels; };
using HdrFaceRenderer = std::function<Result<HdrFace>(const Mat4& view_proj, Vec3 eye, u32 size, CaptureMode, const ProbeContent&)>;
Result<CapturedHdrCube> route_capture_cube(const CubeCaptureRequest&, const HdrFaceRenderer&);   // probe_capture.cpp, BK7a

}  // namespace echo::render
