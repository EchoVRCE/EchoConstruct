#pragma once

// PNG -> RGBA8, for the images a glTF material binds.
//
// ★★ WHY THIS IS HERE AT ALL. Blender writes PNG, glTF's specification allows only PNG and JPEG,
//    and this tree carries no inflate and no third-party dependency (third_party/pins.tsv holds one
//    row and it is not an image library). Without a decoder the texture path stops at "the image
//    resolves" -- which is where the last packet left it.
//
// ★ IT REFUSES EVERYTHING IT CANNOT DO, BY NAME. 16-bit channels, interlaced images and the
//   ancillary chunks are not decoded and are not guessed at: a decoder that silently mishandles a
//   bit depth produces a picture that is wrong rather than absent, and absent is the failure that
//   gets fixed. What it does support is what Blender emits: 8-bit greyscale, greyscale+alpha,
//   palette, RGB and RGBA, non-interlaced.

#include <cstdint>
#include <string>
#include <vector>

namespace echo::importers::mesh {

struct RgbaImage {
    std::uint32_t             width{};
    std::uint32_t             height{};
    bool                      had_alpha{false};   // the SOURCE carried alpha, before expansion
    std::vector<std::uint8_t> rgba;               // width * height * 4, row 0 first
};

// Returns false and fills `error` with a reason that names the defect. Never partially fills `out`.
bool decode_png(const std::vector<std::uint8_t>& bytes, RgbaImage& out, std::string& error);

// Raw DEFLATE (RFC 1951) and zlib (RFC 1950). Exposed because the PNG path is not the only thing in
// this project that will need them, and because a decoder is far easier to test directly.
// They stop with an error once the output passes `most` bytes: a small file can unpack to a thousand times its size.
bool inflate_raw(const std::uint8_t* data, std::size_t size, std::size_t most, std::vector<std::uint8_t>& out,
                 std::string& error);
bool inflate_zlib(const std::uint8_t* data, std::size_t size, std::size_t most, std::vector<std::uint8_t>& out,
                  std::string& error);

}  // namespace echo::importers::mesh
