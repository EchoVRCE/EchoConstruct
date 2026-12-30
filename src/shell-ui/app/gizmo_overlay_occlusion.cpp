// UI_GIZMOS §3.3 shell hook (G5, §5.4): icons behind the scene draw at 0.4 of their alpha. Each frame sends the
// drawn icons' world points to the occlusion probe and dims by the newest answer the GPU has finished, which is
// a few frames old; an answer from before the model last rebuilt is dropped, since its item indices are stale.
#include "gizmo_overlay.hpp"

#include <algorithm>
#include <array>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <ui/gizmo_layout.hpp>

namespace echo::shell {
namespace {

constexpr f32 kOccludedAlphaScale = 0.4f;
constexpr f32 kKeptAlpha = 0.5f;   // §5.4: owner-placed items never drop below it

struct Request {
    u64              serial{};
    u64              revision{};
    std::vector<u32> items;   // the item behind each requested point
};

struct IconOcclusion {
    bool                   enabled{true};
    std::array<Request, 8> requests;   // the probe answers within its 3-slot ring; 8 leaves room for skipped frames
    std::vector<Vec3>      points;
    std::vector<u8>        occluded;   // per item, from the newest answer
    u64                    revision{~0ull};
    u64                    answered{};
    IconOcclusionStats     stats;
};
IconOcclusion g_occlusion;

}  // namespace

void request_icon_occlusion(GizmoOverlayFrame& frame, render::PreviewRenderer& renderer) {
    if (!g_occlusion.enabled || frame.model == nullptr) return;
    Request& request = g_occlusion.requests[frame.serial % g_occlusion.requests.size()];
    request.serial = frame.serial;
    request.revision = frame.model->revision();
    request.items.clear();
    g_occlusion.points.clear();
    for (const u32 i : frame.to_probe) {
        if (g_occlusion.points.size() == render::kMaxOcclusionPoints) break;
        request.items.push_back(i);
        g_occlusion.points.push_back(frame.points[i]);
    }
    renderer.request_occlusion(g_occlusion.points, frame.serial);
    g_occlusion.stats.requested_serial = frame.serial;
    g_occlusion.stats.points = static_cast<u32>(g_occlusion.points.size());
}

std::span<const u8> icons_behind(const ui::GizmoModel& model, const render::PreviewRenderer& renderer) {
    IconOcclusion& o = g_occlusion;
    if (!o.enabled) return {};
    if (o.revision != model.revision()) {
        o.revision = model.revision();
        o.occluded.assign(model.items().size(), 0);
    }
    const render::OcclusionResult answer = renderer.occlusion();
    if (answer.serial != 0 && answer.serial != o.answered) {
        const Request& request = o.requests[answer.serial % o.requests.size()];
        if (request.serial == answer.serial && request.revision == o.revision && request.items.size() == answer.occluded.size()) {
            std::fill(o.occluded.begin(), o.occluded.end(), u8{0});
            u32 behind = 0;
            for (std::size_t k = 0; k < request.items.size(); ++k) {
                o.occluded[request.items[k]] = answer.occluded[k];
                behind += answer.occluded[k];
            }
            o.answered = answer.serial;
            o.stats.answered_serial = answer.serial;
            o.stats.occluded = behind;
        }
    }
    return o.occluded;
}

void apply_icon_occlusion(GizmoOverlayFrame& frame, const render::PreviewRenderer& renderer) {
    IconOcclusion& o = g_occlusion;
    o.stats.dimmed = 0;
    if (!o.enabled || frame.model == nullptr) return;
    (void)icons_behind(*frame.model, renderer);
    for (u32 i = 0; i < frame.alpha.size() && i < o.occluded.size(); ++i) {
        if (o.occluded[i] == 0 || frame.alpha[i] <= 0.f) continue;
        f32 alpha = frame.alpha[i] * kOccludedAlphaScale;
        if (frame.items[i].owner_placed) alpha = std::max(alpha, std::min(frame.alpha[i], kKeptAlpha));
        frame.alpha[i] = alpha;
        ++o.stats.dimmed;
    }
}

}  // namespace echo::shell
