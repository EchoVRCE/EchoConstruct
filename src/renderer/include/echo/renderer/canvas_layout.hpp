#pragma once

// A UI canvas laid out as the game's GUI renderer draws it: the quads its shipped GUI shaders consume
// (gui_shader_contract.hpp), in draw order, with the textures they sample. CPU only.
//
// The text path follows libr15 CUICanvasInstance::RenderPrimitives -> CGUIRenderer::DrawText ->
// BuildTextVertices
// hold the evidence. Text shows the authored default string; runtime values are not substituted.

#include <array>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/tt_font.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/renderer/gui_shader_contract.hpp>
#include <echo_contracts.hpp>

namespace echo::render {

enum class PlateReason : u8 { MissingAsset, DecodeFailed, Unsupported, NoReceiver, FontMissing, ChildMissing,
                              OverBudget, Pending, UiOff, DrawFailed, Count };

// One flush of the game's GUI batcher: consecutive quads sharing a texture, a program and the text
// constants. The raster binds these into GuiConstants for each batch.
struct CanvasBatch {
    u32                  first{};
    u32                  count{};
    u32                  texture{};          // index into CanvasQuads::textures
    gui::GuiPixelProgram program{gui::GuiPixelProgram::Sprite};
    f32                  font_scale{};       // k_font_scale: prim font size / the chosen size's pixel size
    f32                  msdf_range{};       // k_msdf_range: the font header's +24 (4 on every stock font) [I]
    f32                  msdf_scalefactor{}; // k_msdf_scalefactor: the font header's +20 (1.0 on every stock font) [I]
};

struct CanvasQuads {
    u64                       canvas{};          // the caller's key; UiCanvas carries no name of its own
    u32                       width{}, height{};
    u32                       pixel_format{};    // DXGI_FORMAT of the render target [I] (U3 settles it)
    std::vector<gui::GuiQuad> quads;
    std::vector<u64>          textures;          // texture or glyph-atlas symbols; 0 = the renderer's white texture
    u32                       pipeline_mask{};   // bit GuiPixelProgram: a program some quad uses
    std::vector<std::string>  missing;           // non-empty -> Partial (design §8.7)
    std::vector<CanvasBatch>  batches;           // covers quads in order
    std::vector<std::string>  skipped;           // prims of a kind not drawn here (masks, types 4 to 6)
    // The canvas header's placement, read by CUICanvasInstance::Render: modes 3 and 4
    // draw in the world, 2 only into the RT.
    u32                       header_mode{};     // +28
    u32                       facing{};          // +32: 1 turns the canvas to the camera
    f32                       authored[2]{};     // +20, +24 (the pixel size when unset)
    f32                       pivot[2]{};        // +68, +72: canvas-normalised, y from the top
};
inline constexpr u32 kCanvasModeWorld = 3, kCanvasModeWorldRt = 4;

struct CanvasFonts { std::function<const codecs::TtFont*(u64)> font; };
struct CanvasChildren { std::function<const codecs::UiCanvas*(u64)> canvas; };

inline constexpr u32 kCanvasMaxDepth = 8;
inline constexpr u32 kCanvasPixelFormat = 29;   // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB [I]

// Errors only for a canvas that is not Honest (CANVAS.UNSUPPORTED). Missing fonts, glyphs and child
// canvases leave the rest laid out and are listed in `missing`.
// SampleNames: a player name's authored filler (a row of Ws, as wide as a name can get) shows as a made-up name.
enum class SampleNames : u8 { No, Yes };
Result<CanvasQuads> layout_canvas(const codecs::UiCanvas&, const CanvasFonts&, const CanvasChildren&, SampleNames = SampleNames::No);

// The draw-mode rule DrawText applies: the first size after the primary whose pixel size reaches
// min(font_size, 64), else the primary. Exposed for the tests and the inspector.
const codecs::TtSize& canvas_text_size(const codecs::TtFont&, u32 font_size) noexcept;

// The size a canvas's prims are authored in: header +20/+24, which the layout scales onto the width x height
// RT (+12/+16). On 129 of 277 corpus canvases the root prims reach past the RT size; the timer board's
// "00:00:00" is authored in 2048 x 512 for a 1024 x 256 RT. Zero falls back to the RT size.
std::array<f32, 2> canvas_authored_size(const codecs::UiCanvas&) noexcept;

struct PlateImage { u32 width, height; std::vector<u8> rgba; };
PlateImage make_failure_plate(PlateReason, std::string_view detail, u32 width, u32 height, std::span<const u8> ui_font_ttf);
std::string_view plate_text(PlateReason) noexcept;

// The CPU reference the GPU raster is compared against. Textures arrive as RGBA8. Symbol 0 samples white
// (the game's DrawRect and its null texture); a symbol the callback cannot supply samples
// missing_texture_image(), as the raster does, so a texture absent from the install never draws as plain white.
struct TexelImage { u32 width{}, height{}; bool srgb{}; std::vector<u8> rgba; };
struct CanvasTexels { std::function<const TexelImage*(u64)> texture; };
const TexelImage& missing_texture_image();   // 16x16 magenta/black checker, 4-texel cells, UNORM
std::vector<u8> rasterize_canvas_reference(const CanvasQuads&, const CanvasTexels&);   // RGBA8, sRGB-encoded

}  // namespace echo::render
