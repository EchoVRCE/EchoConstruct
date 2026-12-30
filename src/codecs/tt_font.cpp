#include <echo/codecs/tt_font.hpp>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace echo::codecs {

namespace {

constexpr std::size_t kHeaderBytes = 88;
constexpr std::size_t kSizeBytes = 152;
constexpr std::size_t kGlyphBytes = 32;
constexpr std::size_t kSizesDesc = 32;
constexpr std::size_t kGlyphDesc = 24;
constexpr std::size_t kKerningDesc = 80;
constexpr std::size_t kDescBytesAt = 8, kDescCapacityAt = 40, kDescCountAt = 48;
constexpr u64 kMaxCapacity = u64{1} << 24;

template <class T>
T load(std::span<const u8> bytes, std::size_t at) {
    T v{};
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

template <class T>
void store(std::span<u8> bytes, std::size_t at, T v) {
    std::memcpy(bytes.data() + at, &v, sizeof v);
}

Result<TtFont> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CTTFontResourceWin10";
    return Result<TtFont>(std::vector<Diagnostic>{std::move(d)});
}

bool resting(std::span<const u8> bytes, std::size_t desc, u64 stride) {
    const u64 capacity = load<u64>(bytes, desc + kDescCapacityAt);
    return load<u64>(bytes, desc) == 0 && capacity <= kMaxCapacity && load<u64>(bytes, desc + kDescCountAt) <= capacity
           && load<u64>(bytes, desc + kDescBytesAt) == capacity * stride;
}

void clear(std::span<u8> unnamed, std::size_t at, std::size_t width) { std::memset(unnamed.data() + at, 0, width); }

// A sentinel's capacity grows to hold its count; the byte size follows the capacity.
void store_count(std::span<u8> out, std::size_t desc, u64 count, u64 stride) {
    store(out, desc + kDescCountAt, count);
    if (load<u64>(out, desc + kDescCapacityAt) < count) {
        store(out, desc + kDescCapacityAt, count);
        store(out, desc + kDescBytesAt, count * stride);
    }
}

// The glyph rows follow the size headers with the first size's rows LAST: size k's glyph positions land in
// size k's atlas only in this order (GIZMO_U3, checked on the atlas pixels of all 4 stock fonts).
std::vector<std::size_t> glyph_row_order(std::size_t sizes) {
    std::vector<std::size_t> order;
    for (std::size_t s = 1; s < sizes; ++s) order.push_back(s);
    if (sizes > 0) order.push_back(0);
    return order;
}

}  // namespace

Result<TtFont> decode_tt_font(std::span<const u8> bytes) {
    if (bytes.size() < kHeaderBytes) return refuse("FMT.TTFONT.SHORT", "shorter than the 88-B header");
    if (!resting(bytes, kSizesDesc, kSizeBytes)) return refuse("FMT.TTFONT.TABLE", "the size table descriptor is not a resting table");
    const u64 extra = load<u64>(bytes, kSizesDesc + kDescCountAt);
    if (extra + 1 > (bytes.size() - kHeaderBytes) / kSizeBytes) return refuse("FMT.TTFONT.SIZES", "the sizes overrun the file");

    TtFont font;
    std::memcpy(font.header_unnamed.data(), bytes.data(), kHeaderBytes);
    font.atlas_width = load<u32>(bytes, 0);
    font.atlas_height = load<u32>(bytes, 4);
    clear(font.header_unnamed, 0, 8);
    clear(font.header_unnamed, kSizesDesc + kDescCountAt, 8);

    std::size_t rows = kHeaderBytes + (extra + 1) * kSizeBytes;
    font.sizes.resize(static_cast<std::size_t>(extra + 1));
    for (std::size_t s = 0; s < font.sizes.size(); ++s) {
        const std::size_t at = kHeaderBytes + s * kSizeBytes;
        const std::span<const u8> raw = bytes.subspan(at, kSizeBytes);
        const std::string which = "size " + std::to_string(s);
        if (!resting(raw, kGlyphDesc, kGlyphBytes)) return refuse("FMT.TTFONT.TABLE", which + "'s glyph descriptor is not a resting table");
        if (load<u64>(raw, kKerningDesc + kDescCountAt) != 0 || load<u64>(raw, kKerningDesc + kDescCapacityAt) != 0) {
            return refuse("FMT.TTFONT.KERNING", which + " carries kerning rows, whose layout no stock font shows");
        }
        TtSize& size = font.sizes[s];
        std::memcpy(size.unnamed.data(), raw.data(), kSizeBytes);
        size.pixel_size = load<u32>(raw, 0);
        size.line_height = load<u32>(raw, 4);
        size.descent = load<i32>(raw, 8);
        size.scale = load<f32>(raw, 16);
        size.atlas = load<u64>(raw, 136);
        size.primary = load<u32>(raw, 144);
        for (std::size_t field : {0, 4, 8, 16, 144}) clear(size.unnamed, field, 4);
        clear(size.unnamed, 136, 8);
        clear(size.unnamed, kGlyphDesc + kDescCountAt, 8);

        size.glyphs.resize(static_cast<std::size_t>(std::min<u64>(load<u64>(raw, kGlyphDesc + kDescCountAt), bytes.size() / kGlyphBytes + 1)));
    }
    for (const std::size_t s : glyph_row_order(font.sizes.size())) {
        TtSize&           size = font.sizes[s];
        const std::string which = "size " + std::to_string(s);
        if (size.glyphs.size() > (bytes.size() - rows) / kGlyphBytes) return refuse("FMT.TTFONT.GLYPHS", which + "'s glyph rows overrun the file");
        for (TtGlyph& g : size.glyphs) {
            const std::span<const u8> row = bytes.subspan(rows, kGlyphBytes);
            std::memcpy(g.unnamed.data(), row.data(), kGlyphBytes);
            g.codepoint = load<u32>(row, 0);
            std::memcpy(g.atlas_pos, row.data() + 4, 4);
            std::memcpy(g.size, row.data() + 8, 4);
            std::memcpy(g.quad_size, row.data() + 12, 4);
            std::memcpy(g.bearing, row.data() + 16, 4);
            g.advance = load<u32>(row, 20);
            clear(g.unnamed, 0, 24);
            rows += kGlyphBytes;
        }
        const bool ascending = std::adjacent_find(size.glyphs.begin(), size.glyphs.end(), [](const TtGlyph& a, const TtGlyph& b) {
                                   return a.codepoint >= b.codepoint;
                               }) == size.glyphs.end();
        if (!ascending) return refuse("FMT.TTFONT.ORDER", which + "'s codepoints are not ascending");
    }
    if (rows != bytes.size()) {
        return refuse("FMT.TTFONT.CLOSURE", std::to_string(bytes.size() - rows) + " bytes after the glyph rows are unlocated");
    }
    return Result<TtFont>(std::move(font));
}

std::vector<u8> encode_tt_font(const TtFont& font) {
    std::size_t total = kHeaderBytes + font.sizes.size() * kSizeBytes;
    for (const TtSize& s : font.sizes) total += s.glyphs.size() * kGlyphBytes;
    std::vector<u8> out(total, 0);
    const std::span<u8> o(out);
    std::memcpy(out.data(), font.header_unnamed.data(), kHeaderBytes);
    store(o, 0, font.atlas_width);
    store(o, 4, font.atlas_height);
    store_count(o, kSizesDesc, font.sizes.empty() ? 0 : font.sizes.size() - 1, kSizeBytes);

    std::size_t rows = kHeaderBytes + font.sizes.size() * kSizeBytes;
    for (std::size_t s = 0; s < font.sizes.size(); ++s) {
        const TtSize& size = font.sizes[s];
        const std::span<u8> raw = o.subspan(kHeaderBytes + s * kSizeBytes, kSizeBytes);
        std::memcpy(raw.data(), size.unnamed.data(), kSizeBytes);
        store(raw, 0, size.pixel_size);
        store(raw, 4, size.line_height);
        store(raw, 8, size.descent);
        store(raw, 16, size.scale);
        store(raw, 136, size.atlas);
        store(raw, 144, size.primary);
        store_count(raw, kGlyphDesc, size.glyphs.size(), kGlyphBytes);
    }
    for (const std::size_t s : glyph_row_order(font.sizes.size())) {
        for (const TtGlyph& g : font.sizes[s].glyphs) {
            const std::span<u8> row = o.subspan(rows, kGlyphBytes);
            std::memcpy(row.data(), g.unnamed.data(), kGlyphBytes);
            store(row, 0, g.codepoint);
            std::memcpy(row.data() + 4, g.atlas_pos, 4);
            std::memcpy(row.data() + 8, g.size, 4);
            std::memcpy(row.data() + 12, g.quad_size, 4);
            std::memcpy(row.data() + 16, g.bearing, 4);
            store(row, 20, g.advance);
            rows += kGlyphBytes;
        }
    }
    return out;
}

const TtGlyph* glyph(const TtSize& size, u32 codepoint) noexcept {
    const auto it = std::lower_bound(size.glyphs.begin(), size.glyphs.end(), codepoint,
                                     [](const TtGlyph& g, u32 cp) { return g.codepoint < cp; });
    return it != size.glyphs.end() && it->codepoint == codepoint ? &*it : nullptr;
}

std::array<f32, 4> glyph_uv(const TtFont& font, const TtGlyph& g) noexcept {
    if (font.atlas_width == 0 || font.atlas_height == 0) return {};
    const f32 w = static_cast<f32>(font.atlas_width), h = static_cast<f32>(font.atlas_height);
    return {g.atlas_pos[0] / w, g.atlas_pos[1] / h, (g.atlas_pos[0] + g.size[0]) / w, (g.atlas_pos[1] + g.size[1]) / h};
}

}  // namespace echo::codecs
