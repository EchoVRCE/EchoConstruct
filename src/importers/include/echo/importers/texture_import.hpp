#pragma once
// Texture import (MATERIALS_SPLITTER §6.8, packet P7a): an image file becomes a role-correct, fully resident block
// texture with a full mip chain, in the format stock uses for the input it replaces; Save as PNG goes back out.

#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/foundation/keys.hpp>

#include <echo_contracts.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::importers {

// How the importer treats a shader input, from its name (the routes' classification).
codecs::InputRole input_role(u64 input_name) noexcept;

// The DXGI format an imported texture takes for `input` on stock row (shaderset, element): the census entry for
// that row, else the format most census rows give the input, else the role default (Albedo and Emissive BC7_SRGB,
// Surface and unknown roles BC7_UNORM, Opacity BC4). A Normal input has no default: it must come from the census
// (X3), and is refused when the census never saw it.
Result<u32> stock_input_format(u64 shaderset, u32 element, u64 input);

namespace detail {
// Test seams for the must-fails of design §11; production callers leave this at None.
enum class ImportMutant : u8 { None, MipsInStoredSpace, NearestResize };
}  // namespace detail

// The stock slot a texture is imported for: with it, a BC1 slot takes an alpha-capable format the census lists
// (alpha_format_alternative) when the image's alpha is not on/off.
struct CensusSlot {
    u64 shaderset{};
    u32 element{};
    u64 input{};
};

// For a BC1 census slot: the BC3/BC7 format of the same sRGB class the census lists for this input, preferring the
// same (shaderset, element), then the same shaderset, then the most textures. nullopt when the slot is not BC1 or
// the census lists none.
std::optional<u32> alpha_format_alternative(const CensusSlot&);

struct TextureImportRequest {
    std::span<const u8> file;              // the image file's bytes
    std::string_view    file_name;         // its extension picks the decoder: png jpg jpeg bmp tif tiff gif tga hdr dds
    u32                 dxgi_format{};     // from stock_input_format
    std::optional<CensusSlot> census_slot; // the slot `dxgi_format` came from, when known
    codecs::InputRole   role{codecs::InputRole::Albedo};
    codecs::BcEncoder*  gpu{};             // BC7 encodes here when given (make_gpu_bc_encoder); else CPU quick mode
    codecs::BcQuality   bc7_quality{codecs::BcQuality::Fast};   // the CPU BC7 search (BcEncoder::bc7)
    detail::ImportMutant mutant{detail::ImportMutant::None};
};

// The source image's alpha over every texel: None when it is 1 throughout, Binary when only 0 and 1 occur, else Graded.
enum class TextureAlpha : u8 { None, Binary, Graded };

struct TextureImportResult {
    model::TextureBody      body;          // smallest mip first, fully resident
    u32                     source_width{}, source_height{};
    u64                     resident_bytes{};
    std::vector<Diagnostic> notes;         // Info: resized, above 2048 (video memory), BC1 alpha reduced, GPU fallback
    TextureAlpha            alpha{TextureAlpha::None};   // the source file's, before any resize or encode
};

// Decodes, resizes to a power of two per side (at most 4096; box filter down, cubic up, in linear light for sRGB
// formats), builds the full mip chain in linear light (normals renormalised per mip) and encodes every mip.
// The CPU path is deterministic: identical inputs give identical bytes.
Result<TextureImportResult> import_texture(const TextureImportRequest&);

// MATED P2 (frozen by seam S0): the half of import_texture after decoding. For the same pixels it gives bytes
// identical to import_texture (P2 refactors import_texture to call it).
struct PixelImportRequest {
    u32 width{}, height{};
    std::span<const f32> rgba;        // interleaved RGBA; linear light when `linear`, else display-encoded as a decoder gives it
    bool linear{};
    u32 dxgi_format{};
    std::optional<CensusSlot> census_slot;
    codecs::InputRole role{codecs::InputRole::Albedo};
    codecs::BcEncoder* gpu{};
    codecs::BcQuality bc7_quality{codecs::BcQuality::Fast};
    detail::ImportMutant mutant{detail::ImportMutant::None};
};
Result<TextureImportResult> import_texture_pixels(const PixelImportRequest&);

// Where an imported file came from, so the slot can offer Reload when the file changes.
struct TextureSourceStamp {
    std::filesystem::path path;
    u64                   bytes{};
    u64                   last_write{};    // file_time_type ticks
    bool operator==(const TextureSourceStamp&) const = default;
};
Result<TextureSourceStamp> texture_source_stamp(const std::filesystem::path&);
// Reads the file and imports it; `request.file` and `request.file_name` are taken from the path.
Result<TextureImportResult> import_texture_file(const std::filesystem::path&, TextureImportRequest request, TextureSourceStamp* stamp = nullptr);

// A picture file's size, whether it has see-through parts, and a small copy to show before it is imported.
struct PictureInfo {
    u32              width{}, height{};
    TextureAlpha     alpha{TextureAlpha::None};
    u32              small_width{}, small_height{};
    std::vector<u32> small_rgba;   // R in the low byte, sRGB, top row first
};
Result<PictureInfo> read_picture_info(const std::filesystem::path&, u32 small_side);

// The key an imported texture is stored under: map_scoped(level, "tex/<stem>/<n>").
Result<keys::MapScopedKey> imported_texture_key(std::string_view level, std::string_view stem, u32 n);
// The same key, byte for byte, with the stem spelled by `stem` (rows 75 and 79).
Result<keys::MapScopedKey> imported_texture_key(std::string_view level, const foundation::HexKey& stem, u32 n);

// Save as PNG: the largest mip, 8-bit RGBA, sRGB formats written as stored. BC4 is written grey; BC5 as R and G,
// with B rebuilt as the unit normal's Z when `role` is Normal; HDR formats are clamped to 0..1 and sRGB-encoded.
Result<std::vector<u8>> export_texture_png(const model::TextureBody&, codecs::InputRole role);

}  // namespace echo::importers
