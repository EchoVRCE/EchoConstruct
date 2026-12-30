// BAKE_LIGHTS_AUTHORING §7.4 (packet LV): light icon style, screen layout, click cycling and selection wires.
#include <ui/light_gizmos.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

namespace echo::ui {
namespace {

// A point this close to the eye plane has no usable projection.
constexpr f32 kNearestDepth = 0.01f;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalized(Vec3 a) {
    const f32 length = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    return length > 0.f ? scale(a, 1.f / length) : a;
}

Vec4 to_clip(const render::Mat4& view_proj, Vec3 p) { return render::mat4_transform(view_proj, {p.x, p.y, p.z, 1.f}); }

void to_image(const Vec4& clip, f32 width, f32 height, f32& x, f32& y) {
    x = (clip.x / clip.w * 0.5f + 0.5f) * width;
    y = (0.5f - clip.y / clip.w * 0.5f) * height;
}

f32 encode_srgb(f32 linear) {
    return linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.f / 2.4f) - 0.055f;
}

// Two unit axes perpendicular to unit `d` and to each other.
void perpendicular_basis(Vec3 d, Vec3& u, Vec3& v) {
    const Vec3 helper = std::abs(d.y) < 0.99f ? Vec3{0.f, 1.f, 0.f} : Vec3{1.f, 0.f, 0.f};
    u = normalized(cross(d, helper));
    v = cross(d, u);
}

LightWire circle(Vec3 centre, Vec3 axis_a, Vec3 axis_b, f32 radius, u32 segments, bool dashed) {
    LightWire wire;
    wire.dashed = dashed;
    wire.points.reserve(segments + 1);
    for (u32 i = 0; i <= segments; ++i) {
        const f32 angle = 2.f * std::numbers::pi_v<f32> * static_cast<f32>(i % segments) / static_cast<f32>(segments);
        wire.points.push_back(add(centre, add(scale(axis_a, radius * std::cos(angle)),
                                              scale(axis_b, radius * std::sin(angle)))));
    }
    return wire;
}

LightWire line(Vec3 from, Vec3 to, u32 pieces, bool dashed) {
    LightWire wire;
    wire.dashed = dashed;
    wire.points.reserve(pieces + 1);
    for (u32 i = 0; i <= pieces; ++i) {
        const f32 t = static_cast<f32>(i) / static_cast<f32>(pieces);
        wire.points.push_back({from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t, from.z + (to.z - from.z) * t});
    }
    return wire;
}

// A cone from `apex` along unit `d` with half-angle `half_rad`, its edges `range` long, capped by a circle.
void cone(Vec3 apex, Vec3 d, f32 half_rad, f32 range, u32 segments, bool dashed, std::vector<LightWire>& out) {
    Vec3 u, v;
    perpendicular_basis(d, u, v);
    const f32 along = range * std::cos(half_rad);
    const f32 radius = range * std::sin(half_rad);
    const Vec3 cap = add(apex, scale(d, along));
    out.push_back(circle(cap, u, v, radius, segments, dashed));
    const u32 pieces = dashed ? 12 : 1;   // dashes need the edge cut into pieces
    for (const Vec3 side : {u, v, scale(u, -1.f), scale(v, -1.f)}) {
        out.push_back(line(apex, add(cap, scale(side, radius)), pieces, dashed));
    }
}

}  // namespace

Vec3 light_direction(const Quat& world_rot) {
    Quat q = world_rot;
    const f32 norm = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(norm > 0.f)) return {0.f, 0.f, 1.f};
    q = {q.x / norm, q.y / norm, q.z / norm, q.w / norm};
    // q (0,0,1) q^-1, expanded: the third column of q's rotation matrix.
    return normalized({2.f * (q.x * q.z + q.w * q.y), 2.f * (q.y * q.z - q.w * q.x),
                       1.f - 2.f * (q.x * q.x + q.y * q.y)});
}

void apply_light_pose(LightView& view, const Trs& world) {
    view.world = world;
    view.direction = light_direction(world.rot);
}

LightIconStyle light_icon_style(const LightView& view) {
    LightIconStyle style;
    switch (view.kind) {
        case LightKind::Point: style.glyph = LightGlyph::Bulb; break;
        case LightKind::Spot: style.glyph = LightGlyph::Flashlight; break;
        case LightKind::Directional: style.glyph = view.sun ? LightGlyph::SunMedium : LightGlyph::Sun; break;
    }
    switch (view.use) {
        case model::LightUse::Both: style.ring = LightRing::Solid; break;
        case model::LightUse::RuntimeOnly: style.ring = LightRing::None; break;
        case model::LightUse::BakedOnly: style.ring = LightRing::Dashed; break;
    }
    const Rgb& c = view.colour_linear;
    const f32  peak = std::max({c.r, c.g, c.b});
    if (std::isfinite(peak) && peak > 0.f && std::isfinite(c.r + c.g + c.b)) {
        style.tint = {encode_srgb(std::max(c.r, 0.f) / peak), encode_srgb(std::max(c.g, 0.f) / peak),
                      encode_srgb(std::max(c.b, 0.f) / peak)};
    } else {
        style.tint = {0.8f, 0.8f, 0.8f};   // black or broken colour: a neutral icon, never an invisible one
    }
    style.glyph_alpha = view.use == model::LightUse::BakedOnly || view.starts_off ? 0.55f : 1.f;
    style.derived_pip = view.derived;
    return style;
}

std::string light_value_text(const LightView& view) {
    char text[96];
    switch (view.kind) {
        case LightKind::Point: std::snprintf(text, sizeof text, "Point, %.1f m", view.range); break;
        case LightKind::Spot:
            std::snprintf(text, sizeof text, "Spot %.0f\xC2\xB0, %.1f m", view.cone_outer_deg, view.range);
            break;
        case LightKind::Directional: std::snprintf(text, sizeof text, "%s", view.sun ? "Sun" : "Sunlight"); break;
    }
    std::string value = text;
    switch (view.use) {
        case model::LightUse::Both: value += " \xC2\xB7 Both"; break;
        case model::LightUse::RuntimeOnly: value += " \xC2\xB7 Live only"; break;
        case model::LightUse::BakedOnly: value += " \xC2\xB7 Finished only"; break;
    }
    if (view.starts_off) value += ", starts off";
    if (view.derived) value += " \xC2\xB7 derived";
    return value;
}

std::vector<LightIcon> layout_light_icons(std::span<const LightView> views, const render::Mat4& view_proj, f32 width,
                                          f32 height, f32 margin_px, std::span<const bool> keep_visible) {
    std::vector<LightIcon> icons;
    icons.reserve(views.size());
    for (u32 i = 0; i < views.size(); ++i) {
        const Vec4 clip = to_clip(view_proj, views[i].world.pos);
        if (!(clip.w > kNearestDepth)) continue;   // behind the camera, or a NaN position
        LightIcon icon;
        icon.view = i;
        icon.depth = clip.w;
        to_image(clip, width, height, icon.x, icon.y);
        if (!(icon.x >= -margin_px && icon.x <= width + margin_px && icon.y >= -margin_px
              && icon.y <= height + margin_px)) {
            continue;
        }
        icon.alpha = std::clamp((clip.w - kLightIconFadeNear) / (kLightIconFadeFull - kLightIconFadeNear), 0.f, 1.f);
        if (i < keep_visible.size() && keep_visible[i]) icon.alpha = std::max(icon.alpha, 0.5f);
        if (icon.alpha < kLightIconMinAlpha) continue;
        icons.push_back(icon);
    }
    std::sort(icons.begin(), icons.end(), [](const LightIcon& a, const LightIcon& b) {
        return a.depth != b.depth ? a.depth > b.depth : a.view < b.view;
    });
    return icons;
}

std::vector<u32> light_icons_under(std::span<const LightIcon> icons, f32 x, f32 y, f32 radius_px) {
    std::vector<u32> under;
    const f32 radius2 = radius_px * radius_px;
    for (auto icon = icons.rbegin(); icon != icons.rend(); ++icon) {
        const f32 dx = icon->x - x;
        const f32 dy = icon->y - y;
        if (dx * dx + dy * dy <= radius2) under.push_back(icon->view);
    }
    return under;
}

std::optional<LightId> LightPickCycle::click(std::span<const LightId> under, f32 x, f32 y, double now_seconds) {
    if (under.empty()) {
        stack_.clear();
        return std::nullopt;
    }
    const f32  dx = x - x_;
    const f32  dy = y - y_;
    const bool again = !stack_.empty() && dx * dx + dy * dy <= kLightPickCycleSlopPx * kLightPickCycleSlopPx
                       && now_seconds - time_ <= kLightPickCycleSeconds
                       && std::equal(stack_.begin(), stack_.end(), under.begin(), under.end());
    if (!again) {
        stack_.assign(under.begin(), under.end());
        next_ = 0;
    }
    x_ = x;
    y_ = y;
    time_ = now_seconds;
    const LightId pick = stack_[next_];
    next_ = (next_ + 1) % stack_.size();
    return pick;
}

std::vector<LightWire> light_wires(const LightView& view, u32 circle_segments) {
    std::vector<LightWire> wires;
    const u32  segments = std::max(circle_segments, 8u);
    const Vec3 p = view.world.pos;
    const Vec3 d = view.direction;
    if (view.kind == LightKind::Directional) {
        const Vec3 tip = add(p, scale(d, kDirectionalArrowMetres));
        const Vec3 head_base = add(tip, scale(d, -0.15f * kDirectionalArrowMetres));
        const f32  head_half = 0.06f * kDirectionalArrowMetres;
        Vec3 u, v;
        perpendicular_basis(d, u, v);
        wires.push_back(line(p, tip, 1, false));
        for (const Vec3 side : {u, v}) {
            wires.push_back({{add(head_base, scale(side, head_half)), tip, add(head_base, scale(side, -head_half))}, false});
        }
        return wires;
    }
    if (!(view.range > 0.f) || !std::isfinite(view.range)) return wires;
    if (view.kind == LightKind::Point) {
        wires.push_back(circle(p, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, view.range, segments, false));
        wires.push_back(circle(p, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}, view.range, segments, false));
        wires.push_back(circle(p, {0.f, 0.f, 1.f}, {1.f, 0.f, 0.f}, view.range, segments, false));
        return wires;
    }
    constexpr f32 kHalfRadPerDeg = std::numbers::pi_v<f32> / 360.f;   // full cone angle in degrees -> half in radians
    cone(p, d, view.cone_outer_deg * kHalfRadPerDeg, view.range, segments, false, wires);
    if (view.cone_inner_deg > 0.f && view.cone_inner_deg < view.cone_outer_deg) {
        cone(p, d, view.cone_inner_deg * kHalfRadPerDeg, view.range, segments, true, wires);
    }
    return wires;
}

void project_wire(const LightWire& wire, const render::Mat4& view_proj, f32 width, f32 height,
                  std::vector<ScreenSegment>& out) {
    if (wire.points.size() < 2) return;
    Vec4 a = to_clip(view_proj, wire.points[0]);
    for (std::size_t i = 1; i < wire.points.size(); ++i) {
        const Vec4 b = to_clip(view_proj, wire.points[i]);
        const Vec4 from = a;
        a = b;
        if (wire.dashed && (i - 1) % 2 == 1) continue;
        if (!(from.w > kNearestDepth) && !(b.w > kNearestDepth)) continue;
        Vec4 p0 = from;
        Vec4 p1 = b;
        if (!(p0.w > kNearestDepth) || !(p1.w > kNearestDepth)) {
            const f32 t = (kNearestDepth - p0.w) / (p1.w - p0.w);
            const Vec4 cut{p0.x + (p1.x - p0.x) * t, p0.y + (p1.y - p0.y) * t, p0.z + (p1.z - p0.z) * t, kNearestDepth};
            if (p0.w > kNearestDepth) p1 = cut;
            else p0 = cut;
        }
        if (!std::isfinite(p0.x + p0.y + p1.x + p1.y)) continue;
        ScreenSegment segment;
        to_image(p0, width, height, segment.x0, segment.y0);
        to_image(p1, width, height, segment.x1, segment.y1);
        out.push_back(segment);
    }
}

}  // namespace echo::ui
