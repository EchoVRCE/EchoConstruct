#include <echo/renderer/bake.hpp>
#include <echo/renderer/preview.hpp>

#include "internal/bake_routes.hpp"

#include <string>

namespace echo::render {

std::vector<Diagnostic> bake_unbuilt(std::string_view what, std::string_view packet) {
    return {{Severity::Blocking, "BAKE.UNBUILT",
             std::string(what) + " is not built yet (packet " + std::string(packet) + ").", std::string(what), {}}};
}

Result<CapturedHdrCube> PreviewRenderer::capture_cube(const CubeCaptureRequest&) {
    return Result<CapturedHdrCube>(bake_unbuilt("PreviewRenderer::capture_cube", "BK7a"));
}
Status PreviewRenderer::set_runtime_lights(std::span<const bakes::BakeLight>) {
    return Status(bake_unbuilt("PreviewRenderer::set_runtime_lights", "BK14"));
}
bool PreviewRenderer::shading_ready() const { return false; }
bool PreviewRenderer::ball_capture_free() const { return true; }   // submit_capture gives the real answer

Result<CaptureTicket> PreviewRenderer::submit_capture(const FlyCamera&, u32, u32, const CaptureOptions&) {
    return Result<CaptureTicket>(std::vector{Diagnostic{Severity::Blocking, "RND.CAPTURE.UNSUPPORTED",
                                                        "this renderer has no non-blocking capture.", "PreviewRenderer"}});
}

std::optional<Result<CapturedFrame>> PreviewRenderer::try_collect(CaptureTicket) {
    return Result<CapturedFrame>(std::vector{Diagnostic{Severity::Blocking, "RND.CAPTURE.UNSUPPORTED",
                                                        "this renderer has no non-blocking capture.", "PreviewRenderer"}});
}

Status PreviewRenderer::set_probe_cubes(std::span<const u8>) {
    return Status(bake_unbuilt("PreviewRenderer::set_probe_cubes", "REFL R13"));
}
Status PreviewRenderer::set_probe_set(std::span<const u8>, std::span<const u8>) {
    return Status(bake_unbuilt("PreviewRenderer::set_probe_set", "PROBECRASH4"));
}

}  // namespace echo::render
