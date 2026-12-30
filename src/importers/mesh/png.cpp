#include "png.hpp"

#include <cstring>

namespace echo::importers::mesh {
namespace {

// ── DEFLATE (RFC 1951) ──────────────────────────────────────────────────────────────────────────
//
// ★ A CANONICAL HUFFMAN DECODER, NOT A TABLE-DRIVEN ONE. The fast form needs a lookup table sized
//   to the maximum code length and is where subtle bugs live; this walks bit by bit, which is
//   plenty for texture-sized payloads and is small enough to read and be sure of.
class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}

    bool bit(std::uint32_t& out) noexcept {
        if (byte_ >= size_) return false;
        out = (data_[byte_] >> shift_) & 1u;
        if (++shift_ == 8) {
            shift_ = 0;
            ++byte_;
        }
        return true;
    }

    bool bits(std::uint32_t count, std::uint32_t& out) noexcept {
        out = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t b = 0;
            if (!bit(b)) return false;
            out |= b << i;   // DEFLATE packs multi-bit values least-significant-bit first
        }
        return true;
    }

    void align() noexcept {
        if (shift_ != 0) {
            shift_ = 0;
            ++byte_;
        }
    }

    bool take(std::size_t count, const std::uint8_t*& ptr) noexcept {
        if (byte_ + count > size_) return false;
        ptr = data_ + byte_;
        byte_ += count;
        return true;
    }

    std::size_t byte_position() const noexcept { return byte_; }

private:
    const std::uint8_t* data_;
    std::size_t         size_;
    std::size_t         byte_{0};
    std::uint32_t       shift_{0};
};

// A canonical Huffman table built from code lengths, exactly as RFC 1951 §3.2.2 specifies.
class Huffman {
public:
    bool build(const std::uint8_t* lengths, std::uint32_t count) {
        counts_.assign(16, 0);
        symbols_.assign(count, 0);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (lengths[i] > 15) return false;
            ++counts_[lengths[i]];
        }
        // A table where every symbol has length 0 decodes nothing; that is legal (an unused table)
        // and is caught at decode time rather than here.
        counts_[0] = 0;
        std::uint32_t offsets[16]{};
        for (std::uint32_t len = 1; len < 16; ++len) {
            offsets[len] = offsets[len - 1] + counts_[len - 1];
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            if (lengths[i] != 0) symbols_[offsets[lengths[i]]++] = static_cast<std::uint16_t>(i);
        }
        return true;
    }

    bool decode(BitReader& in, std::uint32_t& symbol) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (std::uint32_t len = 1; len < 16; ++len) {
            std::uint32_t b = 0;
            if (!in.bit(b)) return false;
            code |= static_cast<int>(b);
            const int count = static_cast<int>(counts_[len]);
            if (code - first < count) {
                symbol = symbols_[static_cast<std::size_t>(index + (code - first))];
                return true;
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return false;
    }

private:
    std::vector<std::uint32_t> counts_;
    std::vector<std::uint16_t> symbols_;
};

constexpr std::uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10,  11,  13,
                                           15, 17, 19, 23, 27, 31, 35, 43,  51,  59,
                                           67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                           2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::uint16_t kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,
                                         17,   25,   33,   49,   65,   97,    129,   193,
                                         257,  385,  513,  769,  1025, 1537,  2049,  3073,
                                         4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::uint8_t kDistExtra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,  4,  4,  5,  5,  6,
                                          6, 7, 7,  8,  8,  9,  9,  10, 10, 11, 11, 12, 12, 13, 13};

bool inflate_block(BitReader& in, const Huffman& lit, const Huffman& dist, std::size_t most,
                   std::vector<std::uint8_t>& out, std::string& error) {
    for (;;) {
        if (out.size() > most) {
            error = "it unpacks to more than it may";
            return false;
        }
        std::uint32_t symbol = 0;
        if (!lit.decode(in, symbol)) {
            error = "the literal/length stream ended inside a code";
            return false;
        }
        if (symbol < 256) {
            out.push_back(static_cast<std::uint8_t>(symbol));
            continue;
        }
        if (symbol == 256) return true;
        symbol -= 257;
        if (symbol >= 29) {
            error = "a length symbol outside the defined range";
            return false;
        }
        std::uint32_t extra = 0;
        if (!in.bits(kLengthExtra[symbol], extra)) {
            error = "the stream ended inside a length's extra bits";
            return false;
        }
        const std::uint32_t length = kLengthBase[symbol] + extra;

        std::uint32_t dsym = 0;
        if (!dist.decode(in, dsym) || dsym >= 30) {
            error = "a distance symbol outside the defined range";
            return false;
        }
        if (!in.bits(kDistExtra[dsym], extra)) {
            error = "the stream ended inside a distance's extra bits";
            return false;
        }
        const std::size_t distance = kDistBase[dsym] + extra;
        if (distance > out.size()) {
            error = "a back-reference reaches before the start of the output";
            return false;
        }
        // ★ COPIED ONE BYTE AT A TIME, DELIBERATELY. A run whose distance is shorter than its
        //   length overlaps itself and must repeat what it has just written; memcpy or memmove
        //   would give a different, wrong answer for exactly that case.
        std::size_t from = out.size() - distance;
        for (std::uint32_t i = 0; i < length; ++i) out.push_back(out[from + i]);
    }
}

}  // namespace

bool inflate_raw(const std::uint8_t* data, std::size_t size, std::size_t most, std::vector<std::uint8_t>& out,
                 std::string& error) {
    out.clear();
    error.clear();
    BitReader in(data, size);
    for (;;) {
        std::uint32_t final_block = 0;
        std::uint32_t type = 0;
        if (!in.bits(1, final_block) || !in.bits(2, type)) {
            error = "the deflate stream ended before a block header";
            return false;
        }
        if (type == 0) {
            in.align();
            const std::uint8_t* header = nullptr;
            if (!in.take(4, header)) {
                error = "a stored block's length field is truncated";
                return false;
            }
            const std::uint32_t len = static_cast<std::uint32_t>(header[0])
                                      | (static_cast<std::uint32_t>(header[1]) << 8);
            const std::uint32_t nlen = static_cast<std::uint32_t>(header[2])
                                       | (static_cast<std::uint32_t>(header[3]) << 8);
            if ((len ^ 0xFFFFu) != nlen) {
                error = "a stored block's LEN and NLEN disagree";
                return false;
            }
            const std::uint8_t* payload = nullptr;
            if (!in.take(len, payload)) {
                error = "a stored block runs past the end of the stream";
                return false;
            }
            out.insert(out.end(), payload, payload + len);
        } else if (type == 1) {
            // The fixed tables of RFC 1951 §3.2.6.
            std::uint8_t lit_lengths[288];
            for (std::uint32_t i = 0; i < 288; ++i) {
                lit_lengths[i] = i < 144 ? 8 : (i < 256 ? 9 : (i < 280 ? 7 : 8));
            }
            std::uint8_t dist_lengths[30];
            for (std::uint8_t& l : dist_lengths) l = 5;
            Huffman lit;
            Huffman dist;
            if (!lit.build(lit_lengths, 288) || !dist.build(dist_lengths, 30)) {
                error = "the fixed Huffman tables did not build";
                return false;
            }
            if (!inflate_block(in, lit, dist, most, out, error)) return false;
        } else if (type == 2) {
            std::uint32_t hlit = 0;
            std::uint32_t hdist = 0;
            std::uint32_t hclen = 0;
            if (!in.bits(5, hlit) || !in.bits(5, hdist) || !in.bits(4, hclen)) {
                error = "a dynamic block's header is truncated";
                return false;
            }
            hlit += 257;
            hdist += 1;
            hclen += 4;
            static constexpr std::uint8_t kOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                        11, 4,  12, 3, 13, 2, 14, 1, 15};
            std::uint8_t code_lengths[19]{};
            for (std::uint32_t i = 0; i < hclen; ++i) {
                std::uint32_t v = 0;
                if (!in.bits(3, v)) {
                    error = "the code-length alphabet is truncated";
                    return false;
                }
                code_lengths[kOrder[i]] = static_cast<std::uint8_t>(v);
            }
            Huffman code_huff;
            if (!code_huff.build(code_lengths, 19)) {
                error = "the code-length table did not build";
                return false;
            }
            std::vector<std::uint8_t> lengths(hlit + hdist, 0);
            std::uint32_t i = 0;
            while (i < lengths.size()) {
                std::uint32_t symbol = 0;
                if (!code_huff.decode(in, symbol)) {
                    error = "the code-length stream ended inside a code";
                    return false;
                }
                if (symbol < 16) {
                    lengths[i++] = static_cast<std::uint8_t>(symbol);
                    continue;
                }
                std::uint32_t repeat = 0;
                std::uint8_t value = 0;
                if (symbol == 16) {
                    if (i == 0) {
                        error = "a repeat-previous code with nothing to repeat";
                        return false;
                    }
                    value = lengths[i - 1];
                    std::uint32_t extra = 0;
                    if (!in.bits(2, extra)) {
                        error = "a repeat count is truncated";
                        return false;
                    }
                    repeat = 3 + extra;
                } else {
                    std::uint32_t extra = 0;
                    const std::uint32_t width = symbol == 17 ? 3u : 7u;
                    const std::uint32_t base = symbol == 17 ? 3u : 11u;
                    if (!in.bits(width, extra)) {
                        error = "a zero-run count is truncated";
                        return false;
                    }
                    repeat = base + extra;
                }
                if (i + repeat > lengths.size()) {
                    error = "a code-length repeat runs past the end of the table";
                    return false;
                }
                for (std::uint32_t k = 0; k < repeat; ++k) lengths[i++] = value;
            }
            Huffman lit;
            Huffman dist;
            if (!lit.build(lengths.data(), hlit)
                || !dist.build(lengths.data() + hlit, hdist)) {
                error = "a dynamic Huffman table did not build";
                return false;
            }
            if (!inflate_block(in, lit, dist, most, out, error)) return false;
        } else {
            error = "block type 3 is reserved and has no meaning";
            return false;
        }
        if (final_block != 0) return true;
    }
}

bool inflate_zlib(const std::uint8_t* data, std::size_t size, std::size_t most, std::vector<std::uint8_t>& out,
                  std::string& error) {
    if (size < 6) {
        error = "shorter than a zlib header plus checksum";
        return false;
    }
    const std::uint32_t cmf = data[0];
    const std::uint32_t flg = data[1];
    if ((cmf & 0x0Fu) != 8) {
        error = "the zlib compression method is not DEFLATE";
        return false;
    }
    if (((cmf << 8) + flg) % 31u != 0) {
        error = "the zlib header check bits do not divide by 31";
        return false;
    }
    if ((flg & 0x20u) != 0) {
        error = "a preset dictionary is declared and none is available";
        return false;
    }
    return inflate_raw(data + 2, size - 6, most, out, error);
}

// ── PNG ─────────────────────────────────────────────────────────────────────────────────────────
namespace {

std::uint32_t be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
           | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

std::uint8_t paeth(std::uint8_t a, std::uint8_t b, std::uint8_t c) noexcept {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = p > a ? p - a : a - p;
    const int pb = p > b ? p - b : b - p;
    const int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    return pb <= pc ? b : c;
}

}  // namespace

bool decode_png(const std::vector<std::uint8_t>& bytes, RgbaImage& out, std::string& error) {
    out = RgbaImage{};
    error.clear();
    static constexpr std::uint8_t kSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() < 8 || std::memcmp(bytes.data(), kSignature, 8) != 0) {
        error = "the file does not begin with the PNG signature";
        return false;
    }

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t bit_depth = 0;
    std::uint32_t colour_type = 0;
    std::vector<std::uint8_t> palette;
    std::vector<std::uint8_t> palette_alpha;
    std::vector<std::uint8_t> idat;
    bool seen_header = false;

    std::size_t cursor = 8;
    for (;;) {
        if (cursor + 8 > bytes.size()) {
            error = "a chunk header runs past the end of the file";
            return false;
        }
        const std::uint32_t length = be32(bytes.data() + cursor);
        const std::uint8_t* type = bytes.data() + cursor + 4;
        cursor += 8;
        if (cursor + length + 4 > bytes.size()) {
            error = "a chunk's payload runs past the end of the file";
            return false;
        }
        const std::uint8_t* payload = bytes.data() + cursor;

        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (length != 13) {
                error = "IHDR is not 13 bytes";
                return false;
            }
            width = be32(payload);
            height = be32(payload + 4);
            bit_depth = payload[8];
            colour_type = payload[9];
            if (payload[10] != 0 || payload[11] != 0) {
                error = "an unknown compression or filter method";
                return false;
            }
            if (payload[12] != 0) {
                error = "interlaced PNG is not decoded here; re-export without Adam7";
                return false;
            }
            if (bit_depth != 8) {
                error = "only 8-bit channels are decoded here, this image is "
                        + std::to_string(bit_depth) + "-bit";
                return false;
            }
            if (width == 0 || height == 0) {
                error = "a zero dimension";
                return false;
            }
            if (std::uint64_t{width} * height > 16384ull * 16384ull) {
                error = "the image is larger than 16384x16384";
                return false;
            }
            seen_header = true;
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            palette.assign(payload, payload + length);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            palette_alpha.assign(payload, payload + length);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), payload, payload + length);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        cursor += length + 4;   // payload plus its CRC
    }

    if (!seen_header) {
        error = "no IHDR chunk";
        return false;
    }
    if (idat.empty()) {
        error = "no IDAT data";
        return false;
    }

    std::uint32_t channels = 0;
    switch (colour_type) {
        case 0: channels = 1; break;   // greyscale
        case 2: channels = 3; break;   // RGB
        case 3: channels = 1; break;   // palette index
        case 4: channels = 2; break;   // greyscale + alpha
        case 6: channels = 4; break;   // RGBA
        default:
            error = "colour type " + std::to_string(colour_type) + " is not defined";
            return false;
    }
    if (colour_type == 3 && palette.empty()) {
        error = "a palette image with no PLTE chunk";
        return false;
    }

    std::vector<std::uint8_t> raw;
    const std::size_t stride = static_cast<std::size_t>(width) * channels;
    if (!inflate_zlib(idat.data(), idat.size(), (stride + 1) * height, raw, error)) {
        error = "the IDAT stream did not inflate: " + error;
        return false;
    }
    if (raw.size() != (stride + 1) * height) {
        error = "the inflated image is " + std::to_string(raw.size()) + " bytes where "
                + std::to_string((stride + 1) * height) + " were required";
        return false;
    }

    // Defilter in place, row by row. `bpp` is the byte distance to the pixel on the left, which for
    // 8-bit channels is the channel count.
    std::vector<std::uint8_t> pixels(stride * height, 0);
    const std::size_t bpp = channels;
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t filter = raw[(stride + 1) * y];
        const std::uint8_t* src = raw.data() + (stride + 1) * y + 1;
        std::uint8_t* row = pixels.data() + stride * y;
        const std::uint8_t* prev = y == 0 ? nullptr : pixels.data() + stride * (y - 1);
        for (std::size_t x = 0; x < stride; ++x) {
            const std::uint8_t a = x >= bpp ? row[x - bpp] : 0;
            const std::uint8_t b = prev != nullptr ? prev[x] : 0;
            const std::uint8_t c = (prev != nullptr && x >= bpp) ? prev[x - bpp] : 0;
            std::uint8_t value = src[x];
            switch (filter) {
                case 0: break;
                case 1: value = static_cast<std::uint8_t>(value + a); break;
                case 2: value = static_cast<std::uint8_t>(value + b); break;
                case 3:
                    value = static_cast<std::uint8_t>(
                        value + static_cast<std::uint8_t>((static_cast<int>(a) + b) / 2));
                    break;
                case 4: value = static_cast<std::uint8_t>(value + paeth(a, b, c)); break;
                default:
                    error = "filter type " + std::to_string(filter) + " is not defined";
                    return false;
            }
            row[x] = value;
        }
    }

    out.width = width;
    out.height = height;
    out.had_alpha = colour_type == 4 || colour_type == 6
                    || (colour_type == 3 && !palette_alpha.empty());
    out.rgba.assign(static_cast<std::size_t>(width) * height * 4, 255);
    for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) {
        const std::uint8_t* p = pixels.data() + i * channels;
        std::uint8_t* d = out.rgba.data() + i * 4;
        switch (colour_type) {
            case 0:
                d[0] = d[1] = d[2] = p[0];
                break;
            case 2:
                d[0] = p[0];
                d[1] = p[1];
                d[2] = p[2];
                break;
            case 3: {
                const std::size_t index = p[0];
                if (index * 3 + 2 >= palette.size()) {
                    error = "a palette index outside the PLTE chunk";
                    return false;
                }
                d[0] = palette[index * 3];
                d[1] = palette[index * 3 + 1];
                d[2] = palette[index * 3 + 2];
                if (index < palette_alpha.size()) d[3] = palette_alpha[index];
                break;
            }
            case 4:
                d[0] = d[1] = d[2] = p[0];
                d[3] = p[1];
                break;
            default:
                d[0] = p[0];
                d[1] = p[1];
                d[2] = p[2];
                d[3] = p[3];
                break;
        }
    }
    return true;
}

}  // namespace echo::importers::mesh
