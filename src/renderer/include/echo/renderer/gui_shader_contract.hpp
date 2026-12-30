#pragma once

// The game's GUI shaders as a canvas raster binds them: CGStandaloneShaderResourceWin10 `gui_vs` with
// `gui_ps`, `gui_mcsdf_ps`, `gui_truetype_ps` or `gui_color_mask_ps`. Each resource is a 72-B header
// followed by a validator-signed DXBC container (DXIL + RTS0 + STAT reflection).
//
// Every layout below is read from the shipped bytecode, and gui_shader_contract_tests re-reads the
// reflection and the RTS0 part and fails when this file and the bytecode disagree. The draw order and
// the corner order are read from libr15 CGUIRenderer::DrawImage / RenderSingleDraw; they are tagged
// our notes holds the evidence and the [I] items.
//
// The pipeline is bindless. gui_vs pulls GuiVertex rows by SV_VertexID from a StructuredBuffer whose
// descriptor-heap index is GuiVsInputs::vertices_idx; the pixel shaders sample textures by heap index
// from GuiPsInputs. All SRV ranges of root parameter kRootBindlessTable start at table offset 0, so one
// heap index names the same descriptor in every space: the binder puts the vertex buffer, the sprite
// and atlas textures and the mask textures in that one table.

#include <array>
#include <cstddef>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::render::gui {

inline constexpr u32 kResourceHeaderBytes = 72;   // the DXBC container starts here in every GUI resource

enum class GuiProgram : u8 { Vs, Sprite, Mcsdf, TrueType, ColorMask, Count };

struct GuiProgramInfo {
    GuiProgram       program;
    std::string_view name;      // the corpus file stem
    u64              symbol;    // rad_hash(name)
};

inline constexpr std::array<GuiProgramInfo, 5> kGuiPrograms{{
    {GuiProgram::Vs, "gui_vs", 0x41D2C028131C110Dull},
    {GuiProgram::Sprite, "gui_ps", 0x41D2C028131C170Dull},
    {GuiProgram::Mcsdf, "gui_mcsdf_ps", 0xAFE2063A2DD6F22Dull},
    {GuiProgram::TrueType, "gui_truetype_ps", 0x9880A6963CBF5805ull},
    {GuiProgram::ColorMask, "gui_color_mask_ps", 0xAF4585C85063965Bull},
}};

// One row of the vertex table (`VSVertex`, 48 B). Four rows per quad.
struct GuiVertex {
    f32 position[2];        // canvas pixels; gui_vs maps (x, y, 0, 1) through k_world, then k_pass_view_proj[0]
    f32 atlas_extents[2];   // text only, read by the text pixel shaders
    f32 uv[3];              // z is the slice of the Texture2DArray the pixel shader samples
    u32 color;              // RGBA8, R in the low byte, sRGB-encoded: gui_vs linearises it
    f32 extents[4];         // text only
};
static_assert(sizeof(GuiVertex) == 48);
static_assert(offsetof(GuiVertex, position) == 0);
static_assert(offsetof(GuiVertex, atlas_extents) == 8);
static_assert(offsetof(GuiVertex, uv) == 16);
static_assert(offsetof(GuiVertex, color) == 28);
static_assert(offsetof(GuiVertex, extents) == 32);

// cbuffer SGShaderInputs, b0 space100. The vertex stage and the pixel stage each have their own.
struct GuiVsInputs {
    u32 vertices_idx;           // heap index of the GuiVertex StructuredBuffer SRV
};
static_assert(sizeof(GuiVsInputs) == 4);

struct GuiPsInputs {
    u32 sprite_idx;             // heap index of a Texture2DArray SRV (sprite, or glyph atlas pages)
    u32 masktexture_idx[4];     // heap indices of Texture2D SRVs; their alpha multiplies the output
};
static_assert(sizeof(GuiPsInputs) == 20);
static_assert(offsetof(GuiPsInputs, masktexture_idx) == 4);

// cbuffer perpasscb_decl (SGPerPassConstants), b2 space0, 192 B. gui_vs reads k_pass_view_proj[0] only.
struct GuiPerPassConstants {
    f32 rt_size[2];
    f32 inverse_rt_size[2];
    u32 instance_vis_idx;
    u32 shadow_map_rendering;   // HLSL bool
    u32 pad[2];
    f32 clear_color[4];
    u32 rt_num_samples;
    u32 rt_num_fragments;
    f32 pass_vp_size[2];
    f32 pass_view_proj[2][16];  // row-major
};
static_assert(sizeof(GuiPerPassConstants) == 192);
static_assert(offsetof(GuiPerPassConstants, clear_color) == 32);
static_assert(offsetof(GuiPerPassConstants, rt_num_samples) == 48);
static_assert(offsetof(GuiPerPassConstants, pass_vp_size) == 56);
static_assert(offsetof(GuiPerPassConstants, pass_view_proj) == 64);

// cbuffer constants_decl (SGuiConstants), b3 space0, 320 B.
struct GuiConstants {
    u32 voffset;                // first vertex of the draw: row = voffset + SV_VertexID
    f32 msdf_range;
    f32 font_scale;
    f32 msdf_scalefactor;
    u32 text_effects;           // bit kTextEffectDropShadow: gui_vs offsets by dropshadow_offset, colours by dropshadow_color
    f32 outline_thickness;
    f32 outline_padding[2];
    f32 outline_color[4];
    f32 dropshadow_offset[2];
    f32 dropshadow_padding[2];
    f32 dropshadow_color[4];
    f32 colormask_redcolor[4];
    f32 colormask_greencolor[4];
    f32 colormask_bluecolor[4];
    f32 mask_rect[4][4];        // x0, y0, x1, y1 in canvas pixels
    f32 mask_uv[4][4];
    f32 world[16];              // row-major, row-vector convention: p' = (x, y, 0, 1) * world
};
static_assert(sizeof(GuiConstants) == 320);
static_assert(offsetof(GuiConstants, text_effects) == 16);
static_assert(offsetof(GuiConstants, outline_color) == 32);
static_assert(offsetof(GuiConstants, dropshadow_offset) == 48);
static_assert(offsetof(GuiConstants, dropshadow_color) == 64);
static_assert(offsetof(GuiConstants, colormask_redcolor) == 80);
static_assert(offsetof(GuiConstants, mask_rect) == 128);
static_assert(offsetof(GuiConstants, mask_uv) == 192);
static_assert(offsetof(GuiConstants, world) == 256);

inline constexpr u32 kTextEffectDropShadow = 2;

// A pixel is discarded when any of its four mask coordinates leaves [0, 1] or the masked alpha is below
// this. Mask coordinate i is m + (mask_uv[i].xy - m) * mask_uv[i].zw, with m the pixel's position
// normalised to mask_rect[i]; so mask_rect = (0, 0, W, H) with mask_uv = 0 keeps every canvas pixel.
inline constexpr f32 kDiscardAlpha = 1.0e-4f;

// DrawImage's corners and index order: 0 = (x0, y0), 1 = (x0, y1), 2 = (x1, y1), 3 = (x1, y0).
inline constexpr std::array<u16, 6> kQuadIndices{0, 1, 2, 3, 0, 2};
inline constexpr u32 kVerticesPerQuad = 4;

enum class GuiPixelProgram : u8 { Sprite, Mcsdf, TrueType, ColorMask };

struct GuiQuad {
    std::array<GuiVertex, kVerticesPerQuad> corners;
    u32             texture{};        // index into the owner's texture list
    GuiPixelProgram program{GuiPixelProgram::Sprite};
    u32             text_effects{};   // drawn twice when kTextEffectDropShadow is set: shadow pass, then plain
};

inline u32 pack_gui_color(const f32 rgba[4]) noexcept {
    u32 packed = 0;
    for (int i = 0; i < 4; ++i) {
        const f32 c = rgba[i] < 0.f ? 0.f : (rgba[i] > 1.f ? 1.f : rgba[i]);
        packed |= static_cast<u32>(c * 255.f + 0.5f) << (8 * i);
    }
    return packed;
}

// rect and uv are (x0, y0, x1, y1); the corners follow kQuadIndices' order.
inline GuiQuad make_gui_quad(const f32 rect[4], const f32 uv[4], u32 color, f32 slice) noexcept {
    GuiQuad q{};
    const f32 xs[4]{rect[0], rect[0], rect[2], rect[2]};
    const f32 ys[4]{rect[1], rect[3], rect[3], rect[1]};
    const f32 us[4]{uv[0], uv[0], uv[2], uv[2]};
    const f32 vs[4]{uv[1], uv[3], uv[3], uv[1]};
    for (u32 i = 0; i < kVerticesPerQuad; ++i) {
        GuiVertex& v = q.corners[i];
        v.position[0] = xs[i];
        v.position[1] = ys[i];
        v.uv[0] = us[i];
        v.uv[1] = vs[i];
        v.uv[2] = slice;
        v.color = color;
    }
    return q;
}

// k_world for a canvas render target, with k_pass_view_proj[0] = identity: canvas pixel (0, 0) lands on
// NDC (-1, +1) and (width, height) on (+1, -1). The game sets an Ortho of the canvas size there.
inline std::array<f32, 16> gui_canvas_world(u32 width, u32 height) noexcept {
    const f32 w = static_cast<f32>(width), h = static_cast<f32>(height);
    return {2.f / w, 0.f, 0.f, 0.f,  0.f, -2.f / h, 0.f, 0.f,  0.f, 0.f, 1.f, 0.f,  -1.f, 1.f, 0.f, 1.f};
}

// ── Reflection, as the shipped bytecode reports it (the test compares these field by field) ────────
struct GuiField {
    std::string_view name;
    u16              offset;
    u16              size;
};

inline constexpr std::array<GuiField, 5> kGuiVertexFields{{
    {"position", 0, 8}, {"atlasextents", 8, 8}, {"uv", 16, 12}, {"color", 28, 4}, {"extents", 32, 16},
}};

inline constexpr std::array<GuiField, 11> kGuiPerPassFields{{
    {"k_rt_size", 0, 8}, {"k_inverse_rt_size", 8, 8}, {"k_instance_vis_idx", 16, 4},
    {"k_shadow_map_rendering", 20, 4}, {"_pad_397", 24, 4}, {"_pad_398", 28, 4}, {"k_clear_color", 32, 16},
    {"k_rt_num_samples", 48, 4}, {"k_rt_num_fragments", 52, 4}, {"k_pass_vp_size", 56, 8},
    {"k_pass_view_proj", 64, 128},
}};

inline constexpr std::array<GuiField, 23> kGuiConstantsFields{{
    {"k_voffset", 0, 4}, {"k_msdf_range", 4, 4}, {"k_font_scale", 8, 4}, {"k_msdf_scalefactor", 12, 4},
    {"k_text_effects", 16, 4}, {"k_outline_thickness", 20, 4}, {"k_outline_padding", 24, 8},
    {"k_outline_color", 32, 16}, {"k_dropshadow_offset", 48, 8}, {"k_dropshadow_padding", 56, 8},
    {"k_dropshadow_color", 64, 16}, {"k_colormask_redcolor", 80, 16}, {"k_colormask_greencolor", 96, 16},
    {"k_colormask_bluecolor", 112, 16}, {"k_mask_rect0", 128, 16}, {"k_mask_rect1", 144, 16},
    {"k_mask_rect2", 160, 16}, {"k_mask_rect3", 176, 16}, {"k_mask_uv", 192, 16}, {"k_mask_uv1", 208, 16},
    {"k_mask_uv2", 224, 16}, {"k_mask_uv3", 240, 16}, {"k_world", 256, 64},
}};

inline constexpr std::array<GuiField, 1> kGuiVsInputFields{{{"vertices_idx", 0, 4}}};
inline constexpr std::array<GuiField, 5> kGuiPsInputFields{{
    {"sprite_idx", 0, 4}, {"masktexture0_idx", 4, 4}, {"masktexture1_idx", 8, 4},
    {"masktexture2_idx", 12, 4}, {"masktexture3_idx", 16, 4},
}};

constexpr bool fields_end_at(const auto& fields, std::size_t bytes) {
    return fields.back().offset + fields.back().size == bytes;
}
static_assert(fields_end_at(kGuiVertexFields, sizeof(GuiVertex)));
static_assert(fields_end_at(kGuiPerPassFields, sizeof(GuiPerPassConstants)));
static_assert(fields_end_at(kGuiConstantsFields, sizeof(GuiConstants)));
static_assert(fields_end_at(kGuiVsInputFields, sizeof(GuiVsInputs)));
static_assert(fields_end_at(kGuiPsInputFields, sizeof(GuiPsInputs)));

enum class GuiBindKind : u8 { CBuffer, Sampler, Srv };
enum class GuiSrvView : u8 { None, StructuredBuffer, Texture2D, Texture2DArray };   // the SRV view the binder must create
inline constexpr u32 kUnbounded = 0;   // reflection's bind count for an unbounded array

struct GuiBinding {
    std::string_view name;
    GuiBindKind      kind;
    u32              reg;
    u32              space;
    u32              count;
    GuiSrvView       view{GuiSrvView::None};
};

inline constexpr std::array<GuiBinding, 4> kGuiVsBindings{{
    {"SGShaderInputs", GuiBindKind::CBuffer, 0, 100, 1},
    {"perpasscb_decl", GuiBindKind::CBuffer, 2, 0, 1},
    {"constants_decl", GuiBindKind::CBuffer, 3, 0, 1},
    {"gVtxTable", GuiBindKind::Srv, 0, 100, kUnbounded, GuiSrvView::StructuredBuffer},
}};
inline constexpr std::array<GuiBinding, 4> kGuiSpriteBindings{{
    {"SGShaderInputs", GuiBindKind::CBuffer, 0, 100, 1},
    {"k_linear_clamp_sampler_decl", GuiBindKind::Sampler, 3, 100, 1},
    {"gTex2DFloatTable", GuiBindKind::Srv, 0, 1, kUnbounded, GuiSrvView::Texture2D},
    {"gTex2DArrayTable", GuiBindKind::Srv, 0, 3, kUnbounded, GuiSrvView::Texture2DArray},
}};
inline constexpr std::array<GuiBinding, 5> kGuiMcsdfBindings{{   // gui_color_mask_ps binds the same
    {"SGShaderInputs", GuiBindKind::CBuffer, 0, 100, 1},
    {"constants_decl", GuiBindKind::CBuffer, 3, 0, 1},
    {"k_linear_clamp_sampler_decl", GuiBindKind::Sampler, 3, 100, 1},
    {"gTex2DFloatTable", GuiBindKind::Srv, 0, 1, kUnbounded, GuiSrvView::Texture2D},
    {"gTex2DArrayTable", GuiBindKind::Srv, 0, 3, kUnbounded, GuiSrvView::Texture2DArray},
}};
inline constexpr std::array<GuiBinding, 4> kGuiTrueTypeBindings{{
    {"SGShaderInputs", GuiBindKind::CBuffer, 0, 100, 1},
    {"k_linear_clamp_sampler_decl", GuiBindKind::Sampler, 3, 100, 1},
    {"gTex2DFloatTable", GuiBindKind::Srv, 0, 1, kUnbounded, GuiSrvView::Texture2D},
    {"gTex2DArrayFloatTable", GuiBindKind::Srv, 0, 4, kUnbounded, GuiSrvView::Texture2DArray},
}};

// ── RTS0: one root signature (version 1.1) shared by all GUI programs ─────────────────────────────
enum class RootParamKind : u32 { Table = 0, Constants = 1, Cbv = 2, Srv = 3, Uav = 4 };
enum class RootVisibility : u32 { All = 0, Vertex = 1, Hull = 2, Domain = 3, Geometry = 4, Pixel = 5 };

struct GuiRootParam {
    RootParamKind  kind;
    RootVisibility visibility;
    u32            reg;      // root CBVs only
    u32            space;
};

inline constexpr u32 kRootSignatureVersion = 2;   // D3D_ROOT_SIGNATURE_VERSION_1_1
inline constexpr u32 kRootSignatureFlags = 1;     // ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
inline constexpr u32 kRootCbvFlags = 8;           // DATA_STATIC_WHILE_SET_AT_EXECUTE

inline constexpr std::array<GuiRootParam, 14> kGuiRootParams{{
    {RootParamKind::Cbv, RootVisibility::All, 0, 0}, {RootParamKind::Cbv, RootVisibility::All, 1, 0},
    {RootParamKind::Cbv, RootVisibility::All, 2, 0}, {RootParamKind::Cbv, RootVisibility::All, 3, 0},
    {RootParamKind::Cbv, RootVisibility::All, 4, 0}, {RootParamKind::Cbv, RootVisibility::All, 5, 0},
    {RootParamKind::Cbv, RootVisibility::All, 6, 0}, {RootParamKind::Cbv, RootVisibility::All, 7, 0},
    {RootParamKind::Cbv, RootVisibility::Vertex, 0, 100}, {RootParamKind::Cbv, RootVisibility::Hull, 0, 100},
    {RootParamKind::Cbv, RootVisibility::Domain, 0, 100}, {RootParamKind::Cbv, RootVisibility::Pixel, 0, 100},
    {RootParamKind::Table, RootVisibility::All, 0, 0},     // u0..u7 space0
    {RootParamKind::Table, RootVisibility::All, 0, 0},     // the bindless SRV table
}};

inline constexpr u32 kRootPerPass = 2;          // perpasscb_decl, b2
inline constexpr u32 kRootConstants = 3;        // constants_decl, b3
inline constexpr u32 kRootVsInputs = 8;         // GuiVsInputs
inline constexpr u32 kRootPsInputs = 11;        // GuiPsInputs
inline constexpr u32 kRootUavTable = 12;
inline constexpr u32 kRootBindlessTable = 13;

inline constexpr u32 kUavTableDescriptors = 8;
inline constexpr u32 kSrvRangeFlags = 1;        // DESCRIPTORS_VOLATILE
// The bindless table: one unbounded SRV range at t0 per space, every range at table offset 0.
inline constexpr std::array<u32, 31> kBindlessSpaces{
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115};

inline constexpr u32 kStaticSamplerCount = 16;
inline constexpr u32 kLinearClampSampler = 3;   // s3 space100: MIN_MAG_MIP_LINEAR (0x15), CLAMP on u, v, w
inline constexpr u32 kLinearFilter = 0x15;
inline constexpr u32 kAddressClamp = 3;

}  // namespace echo::render::gui
