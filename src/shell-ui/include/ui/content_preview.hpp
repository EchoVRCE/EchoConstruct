#pragma once

// The Content panel's prop thumbnails: one prop alone at the origin, framed from above and to the side.

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/importers/palette_index.hpp>
#include <echo/renderer/preview.hpp>

namespace echo::ui {

class ViewportAssets;

// Base colour and emissive under a soft top-down sun: every prop reads, whatever lighting its level bakes.
// Fullbright draws the base colour flat. Either one is mixed into the preview store's key.
inline constexpr render::ThumbnailLighting kContentPreviewLighting = render::ThumbnailLighting::TopSun;
// Linear; a neutral mid-dark grey. A prop's picture gets a backdrop of its own, see prop_picture.
inline constexpr std::array<f32, 4> kContentPreviewBackground{0.06f, 0.06f, 0.06f, 1.f};

std::string_view thumbnail_lighting_name(render::ThumbnailLighting);

// Draws the actors `nodeids` of `donor` on their own (one prop, or a kit's members in their layout), `edge`
// pixels square. An empty frame: the actors are gone or have nothing to frame. Nullopt: the draw failed (device busy or lost), worth another try later.
std::optional<render::CapturedFrame> render_content_preview(render::PreviewRenderer&, const importers::LoadedLevel& donor,
                                                            ViewportAssets&, std::span<const u64> nodeids, u32 edge,
                                                            render::ThumbnailLighting lighting = kContentPreviewLighting,
                                                            bool draw_ids = false);

// What the Library shows of a prop: from the side that shows most of it, filling the middle 4:3 of the square, on a
// light backdrop when it is dark. One whose own look is next to invisible is drawn as a plain solid. `rgba` is empty when
// there is nothing to draw; nullopt as above.
inline constexpr f32 kPropPictureAspect = 4.f / 3.f;
std::optional<std::vector<u8>> prop_picture(render::PreviewRenderer&, const importers::LoadedLevel& donor, ViewportAssets&,
                                            std::span<const u64> nodeids, u32 edge);

}  // namespace echo::ui
