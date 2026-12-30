#pragma once

// CTTFontResourceWin10: a bitmap-atlas font in one or more pixel sizes (CTTFontSchema). Layout, closed on all
// 4 stock fonts byte-exactly:
//   +0   atlas width, height (u32 each)
//   +32  CTableXT<CTTFontSchema> descriptor (56 B; count +80) for the sizes after the first
//   +88  the first size, then `count` more, 152 B each; each holds a glyph-table descriptor (+24, 32-B rows)
//        and a kerning-table descriptor (+80, empty on every stock font)
//   then each size's glyph rows, in size order, back to back.
// Every stock font is monospaced or nearly so ('W' and 'i' advance alike, or 'i' by 1 px more), so atlas
// widths, not advances, tell glyphs apart.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

struct TtGlyph {                      // 32 B
    std::array<u8, 32> unnamed{};     // named ranges are zero
    u32 codepoint{};                  // +0, ascending in the table
    u16 atlas_pos[2]{};               // +4 top-left in atlas pixels
    u16 size[2]{};                    // +8 width, height in atlas pixels
    u16 quad_size[2]{};               // +12 [I] equals size on every stock glyph
    i16 bearing[2]{};                 // +16 [I] x from the pen, y up from the baseline
    u32 advance{};                    // +20 pixels
};

struct TtSize {                       // one CTTFontSchema, 152 B
    std::array<u8, 152> unnamed{};    // named ranges are zero
    u32 pixel_size{};                 // +0 [I] 32, 16, 11, 9
    u32 line_height{};                // +4 [I]
    i32 descent{};                    // +8 [I] negative
    f32 scale{};                      // +16 [I]
    u64 atlas{};                      // +136 cgtexture resource
    u32 primary{};                    // +144 [I] 1 on the first size of every font, else 0
    std::vector<TtGlyph> glyphs;      // count at +72
};

struct TtFont {
    std::array<u8, 88> header_unnamed{};
    u32 atlas_width{}, atlas_height{};
    std::vector<TtSize> sizes;        // never empty
};

Result<TtFont>          decode_tt_font(std::span<const u8>);
std::vector<u8>         encode_tt_font(const TtFont&);   // writes unnamed bytes, then every named field over them
const TtGlyph*          glyph(const TtSize&, u32 codepoint) noexcept;
std::array<f32, 4>      glyph_uv(const TtFont&, const TtGlyph&) noexcept;   // u0, v0, u1, v1

}  // namespace echo::codecs
