#include <ui/gizmo_layout.hpp>

#include <algorithm>
#include <cmath>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/gizmo_style.hpp>

namespace echo::ui {
namespace {

constexpr f32 kNearFadeStart = 0.25f;   // §5.4 near ramp: 0 below 0.25 m, 1 from 0.75 m
constexpr f32 kNearFadeEnd = 0.75f;
constexpr f32 kCullAlpha = 0.04f;
constexpr f32 kKeptAlpha = 0.5f;        // selected and owner-placed items never drop below this
constexpr f32 kSecondaryAlpha = 0.7f;
constexpr f32 kCullMarginPx = 16.f;
constexpr f32 kMinClipW = 1e-4f;

bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

bool g_part_category_guard = true;

}  // namespace

bool gizmo_draws_icon(const GizmoItem& item) noexcept {
    return item.ref.type == GizmoRef::Type::Actor && item.kind != GizmoKind::ShapeGroup;
}

f32 gizmo_fade(const GizmoItem& item, f32 d, f32 distance_scale) noexcept {
    const GizmoStyle& style = gizmo_style(item.kind);
    const f32 near_ramp = std::clamp((d - kNearFadeStart) / (kNearFadeEnd - kNearFadeStart), 0.f, 1.f);
    const f32 start = style.fade_start_m * distance_scale;
    const f32 end = style.fade_end_m * distance_scale;
    const f32 far_ramp = end > start ? 1.f - std::clamp((d - start) / (end - start), 0.f, 1.f) : (d <= start ? 1.f : 0.f);
    return near_ramp * far_ramp;
}

f32 gizmo_backplate_px(GizmoTier tier) noexcept { return tier == GizmoTier::Primary ? 12.f : 9.f; }

void layout_gizmos(const GizmoModel& model, const render::SceneData* live, std::span<const u8> flags,
                   const GizmoLayoutParams& p, GizmoLayout& out) {
    const std::span<const GizmoItem> items = model.items();
    out.marks.clear();
    out.members.clear();
    out.inputs.clear();
    out.to_probe.clear();
    out.alpha.assign(items.size(), 0.f);
    out.positions.resize(items.size());
    out.survivors = 0;

    out.screen.resize(items.size());   // only read for items whose alpha is set
    const f32 margin = kCullMarginPx * p.px;
    for (u32 i = 0; i < items.size(); ++i) {
        const GizmoItem& item = items[i];
        Vec3 pos = item.position;
        if (live != nullptr && item.placement < live->actor_world.size()) {
            pos = render::affine_translation(live->actor_world[item.placement]);
        }
        out.positions[i] = pos;
        const u8   f = i < flags.size() ? flags[i] : u8{0};
        const bool selected = (f & kGizmoSelected) != 0;
        const bool kept = selected || item.owner_placed || (!g_part_category_guard && item.component != GizmoItem::kNone);
        if ((f & kGizmoHidden) != 0 || !gizmo_draws_icon(item) || !finite(pos)) continue;
        if (!kept && ((p.categories >> static_cast<u32>(item.category)) & 1u) == 0) continue;

        const Vec4 clip = render::mat4_transform(p.view_proj, {pos.x, pos.y, pos.z, 1.f});
        if (!(clip.w > kMinClipW)) continue;
        const f32 x = (clip.x / clip.w * 0.5f + 0.5f) * p.width;
        const f32 y = (0.5f - clip.y / clip.w * 0.5f) * p.height;
        if (!(x >= -margin && y >= -margin && x <= p.width + margin && y <= p.height + margin)) continue;

        const Vec3 to = {pos.x - p.eye.x, pos.y - p.eye.y, pos.z - p.eye.z};
        const bool fades = !selected && item.owner_placed && p.own_fade;
        f32 alpha = gizmo_fade(item, std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z), fades ? 1.f : p.distance);
        if (item.tier == GizmoTier::Secondary) alpha *= kSecondaryAlpha;
        if (kept && !fades) alpha = std::max(alpha, kKeptAlpha);
        if (alpha < kCullAlpha) continue;
        out.to_probe.push_back(i);
        if ((f & kGizmoBehind) != 0 && !selected) continue;

        out.alpha[i] = alpha;
        out.screen[i] = {x, y, clip.w};
        ++out.survivors;
        if (selected) continue;   // selected items skip clustering and draw on top
        out.inputs.push_back({x, y, clip.w, item.priority, i, static_cast<u8>(item.owner_placed ? 1 : 0)});
    }

    out.clusterer.run(out.inputs, p.cluster_px * p.px, out.clusters);
    const auto add_mark = [&](u32 anchor, std::span<const u32> members, bool selected) {
        const Vec3& at = out.screen[anchor];
        GizmoMark mark;
        mark.anchor = anchor;
        mark.first = static_cast<u32>(out.members.size());
        mark.count = static_cast<u32>(members.size());
        mark.x = at.x;
        mark.y = at.y;
        mark.radius = gizmo_backplate_px(items[anchor].tier) * p.px;
        mark.alpha = out.alpha[anchor];
        mark.depth = at.z;
        mark.selected = selected;
        out.members.insert(out.members.end(), members.begin(), members.end());
        out.marks.push_back(mark);
    };
    for (const Cluster& c : out.clusters.clusters) {
        add_mark(c.anchor, std::span<const u32>(out.clusters.members).subspan(c.first, c.count), false);
    }
    for (u32 i = 0; i < items.size(); ++i) {
        if (out.alpha[i] > 0.f && i < flags.size() && (flags[i] & kGizmoSelected) != 0) add_mark(i, std::span<const u32>(&i, 1), true);
    }
    std::stable_sort(out.marks.begin(), out.marks.end(), [](const GizmoMark& a, const GizmoMark& b) {
        if (a.selected != b.selected) return !a.selected;
        return a.depth > b.depth;
    });
}

void gizmo_marks_under(const GizmoLayout& layout, f32 x, f32 y, f32 px, std::vector<u32>& out) {
    out.clear();
    for (u32 m = static_cast<u32>(layout.marks.size()); m-- > 0;) {
        const GizmoMark& mark = layout.marks[m];
        const f32 r = mark.radius + px;
        const f32 dx = x - mark.x;
        const f32 dy = y - mark.y;
        if (dx * dx + dy * dy <= r * r) out.push_back(m);
    }
}

void gizmo_part_items_in_box(const GizmoModel& model, const GizmoLayout& layout, f32 lo_x, f32 lo_y, f32 hi_x, f32 hi_y,
                             std::vector<u32>& out) {
    out.clear();
    const std::span<const GizmoItem> items = model.items();
    for (u32 i = 0; i < items.size() && i < layout.alpha.size(); ++i) {
        if (items[i].component == GizmoItem::kNone || !(layout.alpha[i] > 0.f)) continue;
        const Vec3& at = layout.screen[i];
        if (at.x >= lo_x && at.x <= hi_x && at.y >= lo_y && at.y <= hi_y) out.push_back(i);
    }
}

void set_part_category_guard(bool on) { g_part_category_guard = on; }

}  // namespace echo::ui
