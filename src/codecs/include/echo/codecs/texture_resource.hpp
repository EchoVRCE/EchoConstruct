#pragma once

// cgtextureresourceWin10 -- CGTextureResource, THE TEXTURE PIXELS.
//
// Derived in `recon/texture_layouts/` (TEXTURE_LAYOUTS.md).  Measured over the whole 12,275-asset
// bucket of both shipped levels:
//   closure     12,275/12,275 files; the computed image split tiles 3,079,353,804 payload bytes
//   round-trip  12,275/12,275 files; 150,354,592/150,354,592 resource bytes
//                                  + 2,932,276,268/2,932,276,268 GPU-stream bytes
//   sensitivity 46/46 modelled fields move the bytes
//   ablation    23 killed, 3 survivors, all three DEFECTIVE and each paired with a killer
//   oracles     every streamed-mip id names a RawTexturePackfile asset whose LENGTH ON DISK equals
//               the size this resource states: 17,226/17,226, and the reversed mip order 0/17,226
//
// TWO FILES PER ASSET, always:
//   <level>\cgtextureresourceWin10\<asset>.bin            the 232-byte header + a 24-byte record
//   <level>\0xBEAC1969CB7B8861\<asset>.bin                the GPU STREAM
// 0xBEAC1969CB7B8861 == rad_hash("cgtextureresourceWin10gpu"); it exists for all 12,275/12,275
// assets, and holds 16 zero bytes when the payload is inline.  "GPU stream" is the engine's own
// term for it -- Attach reads it as a SECOND STREAM off the attach context, and the bucket's name
// is the type name with the engine's own "gpu" suffix.  It is never called a companion or
// side file: nothing about this second stream records where a level came from, and
// design/04 s5.5 bans that vocabulary from src/codecs/ precisely so the concept cannot walk back
// in under a familiar word.
//
// CGTextureResource::Attach does exactly:
//     Attach(&data, 232)                      the header
//     Attach(16, &streamrec, 1)               the resident-stream record
//     if (data[+192]) Attach from ctx+48      the payload comes from the GPU stream
//     else            Attach from this stream the payload follows in THIS file
// The payload is a complete DDS file with a DX10 extension header.  The Win10 build hands it
// straight to DirectXTex: the attach raises "Failed for load DDS data for texture '%s' (%s)"
// and calls the DDS memory loader, which skips 128
// bytes of header, or 148 when the DX10 extension bit is set.  It passes flags = 0 -- so NO
// forceSRGB, NO format remap: the DXGI format in the DDS is used verbatim.
//
// Resource format version: CGTextureResource::Version() returns 0x11B1393FF.

#include <cstdint>
#include <string>
#include <vector>

namespace echo::codecs {

// ---------------------------------------------------------------------------------------------
// *** THE COLOUR SPACE OF THE STORED PIXELS ***
//
// It is carried by the DXGI format itself and by nothing else.  An _SRGB format holds sRGB-ENCODED
// bytes and the sampler decodes them to linear on read; every other format holds raw/linear bytes.
// The header states it a second time at +220, and the two agree on 12,275/12,275 assets.
//
// This is the OPPOSITE convention from CGMaterialResource's property blob, where colorspace == 1
// means the stored FLOATS ARE ALREADY LINEAR and only the authoring tool sees sRGB.  Do not carry
// that rule across.  Create the SRV with the format below unchanged: neither force sRGB on a
// linear format nor strip it from an _SRGB one.
bool dxgi_format_is_srgb(std::uint32_t dxgi_format) noexcept;

// (block_w, block_h, bytes_per_block) for every format the corpus contains.  Returns false for a
// format no shipped texture uses -- the table is MEASURED (recon/texture_layouts/tex_fmt2.py fits
// it against the engine's own baked per-mip byte counts and against every payload total, and each
// of the 14 entries is uniquely determined), so it deliberately refuses to guess beyond it.
bool dxgi_format_footprint(std::uint32_t dxgi_format, std::uint32_t& block_w,
                           std::uint32_t& block_h, std::uint32_t& bytes_per_block) noexcept;

// Bytes one 2-D image of this format occupies.  Returns 0 for an unknown format.
std::uint64_t dxgi_image_bytes(std::uint32_t dxgi_format, std::uint32_t w, std::uint32_t h) noexcept;

// The DDS header the payload opens with, field by field.  148 bytes: 4 magic + 124 DDS_HEADER
// + 20 DDS_HEADER_DXT10.  Every shipped payload is DX10-extended (12,275/12,275).
struct TextureDdsHeader {
    std::uint32_t size = 0;             // +4    124 on 12,275/12,275
    std::uint32_t flags = 0;            // +8
    std::uint32_t height = 0;           // +12
    std::uint32_t width = 0;            // +16
    std::uint32_t pitch_or_linear = 0;  // +20
    std::uint32_t depth = 0;            // +24   the real depth of a volume texture
    std::uint32_t mip_count = 0;        // +28   RESIDENT mips, not the full chain
    std::uint32_t reserved1[11]{};      // +32
    std::uint32_t pf_size = 0;          // +76   32 on 12,275/12,275
    std::uint32_t pf_flags = 0;         // +80   DDPF_FOURCC (4) on 12,275/12,275
    char fourcc[4]{};                   // +84   "DX10" on 12,275/12,275
    std::uint32_t rgb_bit_count = 0;    // +88
    std::uint32_t r_mask = 0;           // +92
    std::uint32_t g_mask = 0;           // +96
    std::uint32_t b_mask = 0;           // +100
    std::uint32_t a_mask = 0;           // +104
    std::uint32_t caps = 0;             // +108
    std::uint32_t caps2 = 0;            // +112  0x200000 (VOLUME) on the 722 volume textures
    std::uint32_t caps3 = 0;            // +116
    std::uint32_t caps4 = 0;            // +120
    std::uint32_t reserved2 = 0;        // +124
    std::uint32_t dxgi_format = 0;      // +128  == the resource header's +216 on 12,275/12,275
    std::uint32_t dimension = 0;        // +132  3 == TEXTURE2D (11,553), 4 == TEXTURE3D (722)
    std::uint32_t misc_flag = 0;        // +136  0 on 12,275/12,275 -- no cubemaps ship
    std::uint32_t array_size = 0;       // +140  == the resource header's +208 on 12,275/12,275
    std::uint32_t misc_flags2 = 0;      // +144  0 on 12,275/12,275

    static constexpr std::uint32_t kBytes = 148;
    bool is_volume() const noexcept { return dimension == 4; }
};

// One (array slice, mip level) image inside the payload.  `offset` is ABSOLUTE within the payload,
// counted from the DDS magic, so payload[offset .. offset+bytes) is the texel data as-is.
struct TextureImage {
    std::uint32_t slice = 0;
    std::uint32_t level = 0;   // 0 == the LARGEST resident level
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;   // > 1 only for volume textures
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
};

struct TextureResource {
    static constexpr std::uint32_t kMaxMips = 16;
    static constexpr std::uint32_t kHeaderBytes = 232;
    static constexpr std::uint32_t kStreamRecBytes = 24;
    static constexpr std::uint32_t kPayloadStart = 256;   // 232 + 24, on 12,275/12,275

    // ---- +0: one RawTexturePackfileWin10 asset id per STREAMED mip -------------------------
    //
    // *** THE DISCRIMINATING CONDITION ***  index i counts mips from the SMALLEST.  D3D mip level
    // l is at index (total_mips - 1 - l); index 0 is the 1x1 tail, index total_mips-1 is the full
    // -resolution surface.  The engine's own streamed-mip loader walks `i` DOWN from total_mips-1
    // to resident_mips and reads *(u64*)(data + 8*i) and *(u32*)(data + 128 + 4*i),
    // loading each id as a "RawTexturePackfile" asset.
    //
    // Read the array the other way round and every level lands on the wrong bytes.  The corpus
    // says so twice: the resident payload size equals 148 + the sum of the resident_mips SMALLEST
    // entries on 8,416/8,416 files and on 0/8,416 under the reversed reading, and each streamed
    // id names a packfile whose length on disk equals mip_size[i] on 17,226/17,226 and on 0/17,226
    // reversed.  Neither error throws; both just render the wrong picture.
    // *** COMPARE THE SENTINEL EXACTLY: `!= -1`, NEVER `>= 0`. ***
    // These are rad_hash ids -- UNSIGNED values living in SIGNED storage -- and their top bit is
    // uniformly distributed, so 8,535 of the 17,226 populated slots (49.55%) are NEGATIVE as
    // int64.  All 8,535 name a real shipped RawTexturePackfile asset whose length on disk matches
    // mip_size; not one is a sentinel.  A `< 0` guard is a coin flip, not a validity test: it cost
    // a consumer 10 of arena_a's 25 base colours and 23 of its 61 streamed levels, silently.
    // Same trap as CGMaterialResource's signed CMap keys (MATERIAL_LAYOUTS.md 6.1) -- third time
    // in this project.  No `<`, `>`, `abs` or sort over a rad_hash id without saying which
    // signedness the engine itself uses.
    std::int64_t streamed_mip_asset[kMaxMips]{};   // +0,   -1 == this mip is not streamed
    std::uint32_t mip_size[kMaxMips]{};            // +128, 0xFFFFFFFF == no such mip

    std::uint32_t gpu_stream = 0;    // +192  0 -> payload inline (8,416); 1 -> GPU stream (3,859)
    std::uint32_t full_width = 0;    // +196  the full-resolution surface
    std::uint32_t full_height = 0;   // +200
    std::uint32_t total_mips = 0;    // +204  the WHOLE chain, streamed levels included
    std::uint32_t array_size = 0;    // +208  == the DDS arraySize on 12,275/12,275
    std::uint32_t reserved212 = 0;   // +212  0 on 12,275/12,275; meaning NOT FOUND
    std::uint32_t dxgi_format = 0;   // +216  a DXGI_FORMAT; == the DDS dxgiFormat on 12,275/12,275
    std::uint32_t is_srgb = 0;       // +220  1 <-> dxgi_format is an _SRGB variant, 12,275/12,275
    std::uint32_t is_array = 0;      // +224  403 assets; array_size == 1 on all but 109 of them
    std::uint32_t is_volume = 0;     // +228  722 assets; exactly the DDS dimension == 4 set

    // ---- +232: the resident-stream record --------------------------------------------------
    std::uint32_t res_width = 0;     // +232  == max(1, full_width  >> (total_mips - res_mips))
    std::uint32_t res_height = 0;    // +236  == max(1, full_height >> (total_mips - res_mips))
    std::uint32_t res_mips = 0;      // +240  how many of the smallest mips ship with the resource
    std::uint32_t payload_size = 0;  // +244  == the payload length on 12,275/12,275
    std::uint32_t linear_size = 0;   // +248  == the DDS pitchOrLinearSize on 12,275/12,275
    std::uint32_t rec252 = 0;        // +252  0 on 12,275/12,275; meaning NOT FOUND

    TextureDdsHeader dds;
    std::vector<TextureImage> images;       // slice-major, then level 0..mip_count-1
    std::vector<std::uint8_t> payload;      // the whole DDS blob, headers included

    // Where the payload lives.  When true the resource file is exactly 256 bytes and the GPU
    // stream holds the DDS; when false the DDS follows at byte 256 of the resource file and the
    // GPU stream holds 16 zero bytes.
    bool payload_in_gpu_stream() const noexcept { return gpu_stream != 0; }

    // The stored bytes are sRGB-encoded.  See dxgi_format_is_srgb.
    bool srgb() const noexcept { return is_srgb != 0; }

    // The texel bytes of one image.  `payload.data() + images[i].offset`, length images[i].bytes.
    const std::uint8_t* image_data(std::size_t i) const noexcept;

    // Which array-index slot holds D3D mip level `l` of the full chain, or kMaxMips if out of
    // range.  Use this rather than indexing the arrays directly.
    std::uint32_t slot_for_level(std::uint32_t level) const noexcept;

    // True when D3D mip level `l` is NOT in this file and must be fetched from
    // RawTexturePackfileWin10\<streamed_mip_asset[slot]>.bin, whose length is mip_size[slot].
    // This is the authoritative predicate: it answers from the slot index, never from the id's
    // sign.  Ask it first, then call the accessor below.
    bool level_is_streamed(std::uint32_t level) const noexcept;

    // The RawTexturePackfile asset id for a streamed level, and its byte length.  Returns false
    // when the level is not streamed.  ** Use this instead of indexing streamed_mip_asset
    // yourself. **  It hands back an UNSIGNED id, so the `< 0` test that cost a consumer half its
    // textures is not expressible on the value this returns, and it applies the sentinel test the
    // only correct way: exact equality with -1.
    bool streamed_asset_for_level(std::uint32_t level, std::uint64_t& asset_id,
                                  std::uint32_t& asset_bytes) const noexcept;
};

// ---------------------------------------------------------------------------------------------
// *** THE ONE WRITER, REACHABLE FROM BOTH DIRECTIONS ***
//
// `TextureReader::encode` used to be the only way to emit these bytes, and it operates on the
// reader's own private state -- so a resource that was AUTHORED rather than decoded could not be
// written at all, and the texture half of an export stopped at the Document.
//
// This is that same writer with its body moved out, not a second one: `TextureReader::encode` now
// forwards here.  A decoded resource and an authored one therefore travel identical code, which is
// what stops two encoders existing and one silently drifting from the other -- the failure this
// project has already paid for elsewhere and is still carrying one checked instance of.
//
// PURE: no clock, no filesystem, no ambient input.  `resource` and `gpu` are both cleared first;
// where the payload lands is decided by `TextureResource::gpu_stream`, exactly as on decode.
bool author_texture(const TextureResource&, std::vector<std::uint8_t>& resource,
                    std::vector<std::uint8_t>& gpu, std::string& error);

class TextureReader {
public:
    // `resource` is cgtextureresourceWin10\<asset>.bin and `gpu` is
    // 0xBEAC1969CB7B8861\<asset>.bin.  BOTH are required: the payload is in one or the other and
    // the header word at +192 says which.  Passing an empty GPU stream fails rather than guessing.
    bool decode(const std::vector<std::uint8_t>& resource,
                const std::vector<std::uint8_t>& gpu, std::string& error);

    // Re-emits both files from the model.  The image split, the payload length and the header are
    // recomputed from the decoded fields; nothing is echoed from the input.
    bool encode(std::vector<std::uint8_t>& resource,
                std::vector<std::uint8_t>& gpu, std::string& error) const;

    const TextureResource& resource() const noexcept { return res_; }

    // The computed image split consumed the payload exactly.  CLOSURE IS NOT ROUND-TRIP: a codec
    // that held the payload as one opaque blob would round-trip too and would model nothing.  This
    // is the check a wrong DXGI footprint fails -- measured: refused on 4,296/4,296 BC1 assets when
    // BC1 is given 16 bytes per block, and so on for every one of the 14 formats.
    bool closed() const noexcept { return closed_; }

private:
    TextureResource res_;
    bool closed_ = false;
};

}  // namespace echo::codecs
