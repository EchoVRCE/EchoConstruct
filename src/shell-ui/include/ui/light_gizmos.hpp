#pragma once
// BAKE_LIGHTS_AUTHORING §7.4 (packet LV): how a LightView looks in the viewport and how a click finds it.
// Pure arithmetic over LightViews and the camera's view-projection, so it is tested without ImGui or a GPU.
// The app's light overlay draws what these return. UI_GIZMOS reuses them: G1's GizmoModel takes the style,
// glyph and value text for its light items, G2's clusters replace light_icons_under for stacked icons, and G3's
// wire pass takes light_wires' world polylines instead of projecting them here.
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/renderer/camera.hpp>
#include <ui/light_views.hpp>

namespace echo::ui {

// UI_GIZMOS §5.3, primary tier, at UI scale 1.
inline constexpr f32 kLightIconRadiusPx = 12.f;
inline constexpr f32 kLightIconHitRadiusPx = kLightIconRadiusPx + 1.f;
// UI_GIZMOS §5.5: clicking the same spot again soon cycles through the icons under the cursor.
inline constexpr f32 kLightPickCycleSlopPx = 3.f;
inline constexpr double kLightPickCycleSeconds = 1.0;
// UI_GIZMOS §5.4's near ramp: an icon closer than this fades out, so a light at the camera does not cover the view.
inline constexpr f32 kLightIconFadeNear = 0.25f;
inline constexpr f32 kLightIconFadeFull = 0.75f;
inline constexpr f32 kLightIconMinAlpha = 0.04f;
inline constexpr f32 kDirectionalArrowMetres = 4.f;   // §7.4

// Where the light shines: its world orientation applied to +Z (E14), unit length.
Vec3 light_direction(const Quat& world_rot);
// A gizmo drag's preview pose, applied to the view the way light_views would after the commit.
void apply_light_pose(LightView&, const Trs& world);

// ── Look ────────────────────────────────────────────────────────────────────────────────────────────
enum class LightGlyph : u8 { Bulb, Flashlight, Sun, SunMedium };   // UI_GIZMOS §5.2: LIGHTBULB, FLASHLIGHT, SUN, SUN_MEDIUM
// The ring says whether the bake uses the light: solid = Both, dashed = Baked only, none = Runtime only.
enum class LightRing : u8 { None, Solid, Dashed };
struct LightIconStyle {
    LightGlyph glyph{LightGlyph::Bulb};
    LightRing  ring{LightRing::Solid};
    Rgb        tint{};            // display-referred, 0..1, the light's hue at full brightness
    f32        glyph_alpha{1.f};  // dimmed when the light is not live in game (Baked only, or starts off)
    bool       derived_pip{};     // §7.4's "D" pip
};
LightIconStyle light_icon_style(const LightView&);
// "Spot 45°, 12.0 m · Baked only": the label chip's value after the light's name.
std::string light_value_text(const LightView&);

// ── Icons on screen ─────────────────────────────────────────────────────────────────────────────────
struct LightIcon {
    u32 view{};     // index into the LightView span
    f32 x{}, y{};   // image pixels, origin top-left
    f32 depth{};    // metres along the view axis
    f32 alpha{};    // near fade
};
// Every view in front of the camera, inside the image grown by `margin_px`, and not faded out, in draw order:
// far to near (ties by row), so the nearest is drawn on top. `keep_visible` (may be empty, else one flag per
// view) holds selected lights at alpha 0.5 or more however near they are.
std::vector<LightIcon> layout_light_icons(std::span<const LightView>, const render::Mat4& view_proj, f32 width,
                                          f32 height, f32 margin_px, std::span<const bool> keep_visible = {});
// The views whose icon disc of `radius_px` holds (x, y), top-most first (the reverse of draw order). O(icons).
std::vector<u32> light_icons_under(std::span<const LightIcon>, f32 x, f32 y, f32 radius_px);

// UI_GIZMOS §5.5's click cycling. A click on a stack of icons picks the top one; clicking again within
// kLightPickCycleSlopPx and kLightPickCycleSeconds of the last click, over the same stack, picks the next one down.
class LightPickCycle {
public:
    // `under` is top-most first. Returns the light to select, or nullopt when the click hit no icon.
    std::optional<LightId> click(std::span<const LightId> under, f32 x, f32 y, double now_seconds);

private:
    std::vector<LightId> stack_;
    f32                  x_{}, y_{};
    double               time_{};
    std::size_t          next_{};
};

// ── Selection wires ─────────────────────────────────────────────────────────────────────────────────
struct LightWire {
    std::vector<Vec3> points;   // a world-space polyline
    bool              dashed{};
};
// §7.4: point → its range sphere as three great circles; spot → the outer cone solid and the inner cone dashed,
// each reaching `range` along its edge and capped by a circle; directional → a kDirectionalArrowMetres arrow.
// Nothing for a point or spot whose range is not a positive finite number.
std::vector<LightWire> light_wires(const LightView&, u32 circle_segments = 48);

struct ScreenSegment { f32 x0{}, y0{}, x1{}, y1{}; };
// The wire's segments in image pixels, clipped at the near plane; a dashed wire keeps every other segment.
void project_wire(const LightWire&, const render::Mat4& view_proj, f32 width, f32 height,
                  std::vector<ScreenSegment>& out);

}  // namespace echo::ui
