#pragma once

// CGMaterialResourceWin10 -- the RENDER material: shader constants with names and colour spaces,
// the UV-set names, and the TEXTURE BINDINGS that turn a shader-input name into a texture asset.
//
// NOT the physics/surface material type.  That one lives in CMaterialTypesBVHResource keyed by
// (geomID, primID); our notes measured that all 1,713 files of THIS
// bucket contain zero occurrences of its symbols.
//
// Derived in `recon/material_layouts/` (MATERIAL_LAYOUTS.md).  Every constant in the .cpp carries
// the libr15 address of the engine function it was read out of; nothing was fitted to bytes.
// Measured over the whole 1,713-file bucket:
//   closure     1,713/1,713
//   round-trip  1,713/1,713 files, 5,237,592/5,237,592 bytes   (recon/material_layouts)
//   sensitivity 34/34 modelled fields move the bytes
//   linkage     materialnames[rp.material] == meshshadersets[rp.shaderset].material on 7,861/7,861
//
// ONE file per asset.  CGMaterialResource::Attach performs a single
// Attach(.., 424) and then the EOF assert -- there is NO GPU sidecar, unlike the mesh and shaderset
// resources.  Resource format version 0x11DF1DD9E.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace echo::codecs {

// A 56-byte CTable descriptor / the first 56 bytes of a 64-byte CMap descriptor.  The field split
// is confirmed twice: by InspectTable's own accesses, and by CGMaterial::Initialize
// copying CMemBlock(32) | u64@32 | capacity@40 | count@48.
struct MaterialTableDesc {
    std::uint64_t p_data = 0;       // +0,  0 on 10,278/10,278 stock descriptors
    std::uint64_t size = 0;         // +8,  == element_size * capacity  (LAW D1)
    std::uint64_t p_allocator = 0;  // +16, 0 on 10,278/10,278
    std::uint32_t alignment = 0;    // +24, 0 on 10,278/10,278
    std::uint32_t flags = 0;        // +28, 1 on 10,278/10,278
    std::uint64_t grow = 0;         // +32, 32 on 10,278/10,278; meaning NOT FOUND
    std::uint64_t capacity = 0;     // +40
    std::uint64_t count = 0;        // +48
    std::uint64_t cmap_tail = 0;    // +56, present only on the 64-byte CMap descriptors; 0 on all
};

// SMatPropHandle, one u64, unpacked exactly as CGMaterialResource::GetPropertyValue
// and SetPropertyValue read it.
struct MatPropHandle {
    std::uint32_t offset = 0;      // bits 31:0   BYTE offset into the property blob
    std::uint16_t size = 0;        // bits 47:32  BYTE size; 4, 12 or 16 on 163,492/163,492
    std::uint16_t colorspace = 0;  // bits 63:48  1 == the AUTHORING TOOL shows this in sRGB

    // The whole u64 == 0xFFFFFFFFFFFFFFFF-low-dword means "invalid"; the engine tests
    // `(u32)handle != -1` before touching the blob.
    bool valid() const noexcept { return offset != 0xFFFFFFFFu; }

    // *** The stored floats are LINEAR. ***  colorspace == 1 does NOT mean "these bytes are sRGB":
    // SetPropertyValue converts sRGB -> linear on the way IN from the tool and GetPropertyValue
    // converts linear -> sRGB on the way OUT to the tool.  A renderer feeds the stored value to the
    // shader unchanged; converting again renders every coloured material too dark.
    bool tool_srgb() const noexcept { return colorspace == 1; }
};

// SShaderInputData, 32 B.  Field names and offsets from SShaderInputData::Serialize,
// which ships the strings "engineresource" and "vscale" inline.
struct MaterialShaderInput {
    std::uint64_t inputname = 0;              // +0   CSymbol64
    std::uint64_t textureassetid = 0;         // +8   CSymbol64; 0xFFFF..FF == unbound
    std::uint16_t type = 0;                   // +16
    std::uint16_t layer = 0;                  // +18
    std::uint8_t engineresource = 0;          // +20  0 == "a material may override this by name"
    std::uint8_t excludefromstreaming = 0;    // +21
    std::uint16_t slot = 0;                   // +22
    std::uint32_t uscale_bits = 0;            // +24  f32, held as bits so every pattern survives
    std::uint32_t vscale_bits = 0;            // +28  f32
};

// NRadEngine::CGMaterial::EMaterialType, from head +26.  The engine
// gives the partition numerically; the NAME table was not recoverable, so this is a
// number plus four predicates and nothing is invented on top of it.
bool material_type_is_main_pass(std::uint16_t t) noexcept;
bool material_type_is_transparent(std::uint16_t t) noexcept;
bool material_type_is_shadow(std::uint16_t t) noexcept;
bool material_type_is_prepass(std::uint16_t t) noexcept;

// One render target of NRadEngine::CGMaterial::ConvertToBlendState(EBlendMode, writeMask) , transcribed case for case. The engine's factor and op enums are D3D12's minus one
// (factor 0 ZERO, 1 ONE, 4 SRC_ALPHA, 5 INV_SRC_ALPHA, 8 DEST_COLOR, 9 INV_DEST_COLOR, 15 SRC1_COLOR;
// op 0 ADD, 1 SUBTRACT, 2 REV_SUBTRACT, 3 MIN, 4 MAX), so `value + 1` is the D3D12 constant.
// Every blending consumer (bakes::alpha_class, the preview's pipeline states) reads this one table.
struct EngineBlendState {
    bool         enable = false;
    bool         alpha_to_coverage = false;
    std::uint8_t op = 0, op_alpha = 0;
    std::uint8_t src = 1, dst = 0, src_alpha = 1, dst_alpha = 0;
    std::uint8_t write_mask = 15;
};
constexpr std::uint8_t kEngineBlendAdd = 0;
constexpr std::uint8_t kEngineBlendOne = 1, kEngineBlendInvDestColor = 9, kEngineBlendSrc1Color = 15;
// nullopt past the switch's last case (25): the engine leaves its defaults there.
std::optional<EngineBlendState> engine_blend_state(std::uint16_t blend_mode) noexcept;

struct MaterialResource {
    // ---- the 40-byte head -------------------------------------------------
    std::uint64_t head_symbol = 0;     // +0,  0xFFFF..FF on 1,713/1,713; meaning NOT FOUND
    std::uint32_t color_bits[4]{};     // +8,  f32[4]; 39 distinct values; no reader found
    std::uint16_t blend_mode = 0;      // +24, INFERRED EBlendMode; see MATERIAL_LAYOUTS.md 2
    std::uint16_t material_type = 0;   // +26, EMaterialType
    std::uint32_t flags = 0;           // +28, bit 9 (0x200) = "override shader textures by name"
    std::uint32_t unk32_bits = 0;      // +32, f32 -1.0 on 1,713/1,713
    std::uint32_t unk36 = 0;           // +36, 0 on 1,713/1,713

    // ---- the 24-byte tail -------------------------------------------------
    std::uint64_t class_symbol = 0;    // +400, 5 distinct: generic / r15player / -1 / two unnamed
    std::uint32_t tail408 = 0;         // +408, 0 on 1,713/1,713
    std::uint32_t tail412 = 0;         // +412, == 0 exactly when class_symbol == -1, 1,713/1,713
    std::uint64_t tail416 = 0;         // +416, INFERRED parent material; 28 of 67 names resolve

    // ---- the six tables, in Inspect order --
    MaterialTableDesc desc[6];

    // @+40  CTable<unsigned char>: the shader-constant blob.  Held as u32 words because its byte
    // length is a multiple of 4 on 1,713/1,713 files and every handle size is 4, 12 or 16.
    std::vector<std::uint32_t> properties;
    // @+96  CMap<CSymbol64, SMatPropHandle>, sorted ascending by key AS SIGNED int64 (see below).
    std::vector<std::pair<std::uint64_t, MatPropHandle>> prop_handles;
    // @+160 CTable<CSymbol64>: the UV-SET names.  CGMaterial::UVSets() returns data+160.
    // Entry 0 is rad_hash("map1") on 1,707/1,713.
    std::vector<std::uint64_t> uv_sets;
    // @+216 CMap<unsigned,unsigned>: 747 entries on 36 stock files, NO READER FOUND, not
    // interpreted.  Key signedness untestable -- no stock key reaches 2^31.  Scan it linearly.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> u32_map;
    // @+280 CTable<SShaderInputData>: material-supplied extra inputs (674 rows on 337 files).
    std::vector<MaterialShaderInput> shader_inputs;
    // @+336 CMap<CSymbol64, CSymbol64>: *** THE TEXTURE BINDINGS ***, shader-input name -> texture
    // asset id.  Sorted ascending by key AS SIGNED int64.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> texture_bindings;

    // Does the engine consult texture_bindings at all?  CGShaderSetInstance::InitShaderInputs
    // gates the whole lookup on flags bit 9.  Set on 1,347/1,347
    // stock files with a non-empty map and clear on 366/366 without.
    bool overrides_textures() const noexcept { return (flags & 0x200u) != 0; }

    // *** THE DISCRIMINATING CONDITION ***  Both CSymbol64-keyed CMaps are ordered by the SIGNED
    // 64-bit value of the key, because the engine's own binary searches compare __int64
    // (CGMaterial::GetPropertyHandle, InitShaderInputs).
    // Measured: signed-ascending on 1,454/1,454 and 1,347/1,347 stock files;
    // UNSIGNED-ascending on only 29/1,454 and 0/1,347.  A std::lower_bound over uint64_t keys
    // finds nothing on every textured material, silently, while still round-tripping byte-exactly.
    // These two helpers do it correctly; use them rather than searching the vectors yourself.
    const MatPropHandle* find_property(std::uint64_t name) const noexcept;
    // Returns nullptr when the material does not bind this input; the caller must then keep the
    // SHADERSET row's own textureassetid.  Also returns nullptr when flags bit 9 is clear.
    const std::uint64_t* find_texture(std::uint64_t input_name) const noexcept;

    // The floats a property handle addresses.  Empty when the handle is invalid or out of range.
    // They are LINEAR -- see MatPropHandle::tool_srgb.
    std::vector<float> property_floats(const MatPropHandle& h) const;
};

// The writer MaterialReader::encode forwards to, for a resource built rather than decoded.
// Counts and sizes are derived from the vectors; CMap tables must already be sorted.
std::vector<std::uint8_t> encode_material_resource(const MaterialResource&);

class MaterialReader {
public:
    // `blob` is CGMaterialResourceWin10\<asset>.bin, whole.  There is no second file.
    bool decode(const std::vector<std::uint8_t>& blob, std::string& error);

    // Re-emits the resource from the model.  Byte-exact against every stock file; the encoder
    // derives every offset, size and alignment pad from the model rather than echoing the input.
    std::vector<std::uint8_t> encode() const;

    const MaterialResource& resource() const noexcept { return res_; }

    // The descriptor-driven walk landed exactly on EOF.  CLOSURE IS NOT ROUND-TRIP.
    bool closed() const noexcept { return closed_; }
    // Total alignment pad bytes the walk skipped.  2,940 corpus-wide, in 735 runs of 4.
    std::uint64_t pad_bytes() const noexcept { return pad_bytes_; }

private:
    MaterialResource res_;
    bool closed_ = false;
    std::uint64_t pad_bytes_ = 0;
};

}  // namespace echo::codecs
