#include "internal/bake_routes.hpp"

#include <echo/renderer/camera.hpp>

#include <echo/codecs/bc_decode.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace echo::render {

namespace {

// D3D cube faces in +X, -X, +Y, -Y, +Z, -Z order: the direction a face looks along and the direction
// its top row points to. A face's texel (u, v) holds the radiance arriving along
// forward + (2u - 1) * right - (2v - 1) * up, with right as the D3D cube convention has it.
struct CubeFace {
    Vec3 forward;
    Vec3 up;
};
constexpr CubeFace kCubeFaces[6] = {
    {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}},  {{-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}},
    {{0.f, 1.f, 0.f}, {0.f, 0.f, -1.f}}, {{0.f, -1.f, 0.f}, {0.f, 0.f, 1.f}},
    {{0.f, 0.f, 1.f}, {0.f, 1.f, 0.f}},  {{0.f, 0.f, -1.f}, {0.f, 1.f, 0.f}},
};

// The preview's own far plane: CubeCaptureRequest::far_m == 0 asks for the level's, and the level
// data carries none the preview reads, so the viewport's is the capture-equivalent choice.
constexpr f32 kDefaultFarM = FlyCamera{}.zfar;

void mirror_rows(std::vector<u16>& texels, u32 size) {
    for (u32 y = 0; y < size; ++y) {
        u16* row = texels.data() + static_cast<std::size_t>(y) * size * 4;
        for (u32 x = 0; x < size / 2; ++x) {
            std::swap_ranges(row + x * 4, row + x * 4 + 4, row + (size - 1 - x) * 4);
        }
    }
}

// A surface with no baked lighting (a dynamic prop, a static without a lightmap row) reaches the HDR
// target display-referred, flagged by a negative red (scene.hlsl display_referred). It has no radiance
// to reflect until volume lighting draws it (BK13b), so a probe sees it black; the count says how much.
u32 blacken_standins(std::vector<u16>& texels) {
    u32 standins = 0;
    for (std::size_t t = 0; t < texels.size(); t += 4) {
        const f32 r = codecs::half_to_float(texels[t]);
        if (r >= 0.f && std::isfinite(r)) continue;
        std::fill_n(texels.begin() + static_cast<std::ptrdiff_t>(t), 3, u16{0});
        ++standins;
    }
    return standins;
}

}  // namespace

// The preview's view is right-handed (look_to_rh), so it sees each face mirrored left to right
// against the D3D cube convention, which is left-handed; rendering through the preview's own view
// keeps its triangle winding and culling, and mirroring the rows afterwards gives the D3D face.
Result<CapturedHdrCube> route_capture_cube(const CubeCaptureRequest& request, const HdrFaceRenderer& render_face) {
    using R = Result<CapturedHdrCube>;
    const f32 far_m = request.far_m > 0.f ? request.far_m : kDefaultFarM;
    if (request.face_size == 0 || request.face_size % 4 != 0 || request.near_m <= 0.f || far_m <= request.near_m) {
        return R({{Severity::Blocking, "BAKE.CAPTURE.REQUEST",
                   "a cube capture needs a face size that is a positive multiple of 4 and 0 < near < far (face "
                       + std::to_string(request.face_size) + ", near " + std::to_string(request.near_m) + ", far "
                       + std::to_string(far_m) + ").",
                   "capture_cube", {}}});
    }
    constexpr f32 kQuarterTurn = 1.5707963f;
    const Mat4    proj = perspective_lh(kQuarterTurn, 1.f, request.near_m, far_m);

    CapturedHdrCube cube;
    cube.face_size = request.face_size;
    for (u32 f = 0; f < 6; ++f) {
        const Mat4 view = look_to_rh(request.position, kCubeFaces[f].forward, kCubeFaces[f].up);
        Result<HdrFace> face = render_face(mat4_mul(proj, view), request.position, request.face_size, request.mode, request.content);
        if (!face.has_value()) {
            R failed;
            for (const Diagnostic& d : face.diagnostics()) failed.add(d);
            return failed;
        }
        mirror_rows(face.value().texels, request.face_size);
        if (request.mode == CaptureMode::Probe) cube.standins += blacken_standins(face.value().texels);
        cube.faces[f] = std::move(face.value().texels);
    }
    return R(std::move(cube));
}

}  // namespace echo::render
