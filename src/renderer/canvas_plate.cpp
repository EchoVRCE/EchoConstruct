#include <echo/renderer/canvas_layout.hpp>

#include <algorithm>
#include <cmath>

#pragma warning(push, 0)
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <imstb_truetype.h>
#pragma warning(pop)

namespace echo::render {
namespace {

constexpr u32 kBackground = 0x2B3036;
constexpr u32 kHatch = 0x3A4048;
constexpr u32 kBorder = 0x5A6068;
constexpr u32 kText = 0xC8CCD0;
constexpr u32 kHatchPeriod = 12;
constexpr u32 kHatchWidth = 2;

void put(PlateImage& img, u32 x, u32 y, u32 rgb) {
    u8* p = &img.rgba[(static_cast<std::size_t>(y) * img.width + x) * 4];
    p[0] = static_cast<u8>(rgb >> 16);
    p[1] = static_cast<u8>(rgb >> 8);
    p[2] = static_cast<u8>(rgb);
    p[3] = 255;
}

void blend(PlateImage& img, i32 x, i32 y, u32 rgb, u8 coverage) {
    if (x < 0 || y < 0 || x >= static_cast<i32>(img.width) || y >= static_cast<i32>(img.height) || coverage == 0) return;
    u8* p = &img.rgba[(static_cast<std::size_t>(y) * img.width + static_cast<std::size_t>(x)) * 4];
    const u32 src[3]{(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF};
    for (int i = 0; i < 3; ++i) p[i] = static_cast<u8>((src[i] * coverage + p[i] * (255u - coverage) + 127) / 255);
}

std::vector<u32> codepoints(std::string_view s) {
    std::vector<u32> out;
    for (std::size_t i = 0; i < s.size();) {
        const u8 c = static_cast<u8>(s[i]);
        const std::size_t extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        u32 cp = c & (0x7Fu >> extra);
        for (std::size_t k = 1; k <= extra && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<u8>(s[i + k]) & 0x3Fu);
        out.push_back(cp);
        i += extra + 1;
    }
    return out;
}

f32 line_width(const stbtt_fontinfo& font, const std::vector<u32>& cps, f32 scale) {
    f32 width = 0.f;
    for (std::size_t i = 0; i < cps.size(); ++i) {
        int advance = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&font, static_cast<int>(cps[i]), &advance, &lsb);
        width += static_cast<f32>(advance) * scale;
        if (i + 1 < cps.size()) width += static_cast<f32>(stbtt_GetCodepointKernAdvance(&font, static_cast<int>(cps[i]), static_cast<int>(cps[i + 1]))) * scale;
    }
    return width;
}

void draw_line(PlateImage& img, const stbtt_fontinfo& font, const std::vector<u32>& cps, f32 scale, f32 left, f32 baseline) {
    f32 pen = left;
    for (std::size_t i = 0; i < cps.size(); ++i) {
        const int cp = static_cast<int>(cps[i]);
        int advance = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&font, cp, &advance, &lsb);
        int w = 0, h = 0, xoff = 0, yoff = 0;
        const f32 shift_x = pen - std::floor(pen);
        unsigned char* bitmap = stbtt_GetCodepointBitmapSubpixel(&font, scale, scale, shift_x, 0.f, cp, &w, &h, &xoff, &yoff);
        if (bitmap != nullptr) {
            const i32 ox = static_cast<i32>(std::floor(pen)) + xoff, oy = static_cast<i32>(std::lround(baseline)) + yoff;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) blend(img, ox + x, oy + y, kText, bitmap[y * w + x]);
            stbtt_FreeBitmap(bitmap, nullptr);
        }
        pen += static_cast<f32>(advance) * scale;
        if (i + 1 < cps.size()) pen += static_cast<f32>(stbtt_GetCodepointKernAdvance(&font, cp, static_cast<int>(cps[i + 1]))) * scale;
    }
}

}  // namespace

std::string_view plate_text(PlateReason reason) noexcept {
    switch (reason) {
    case PlateReason::MissingAsset: return "UI (not rendered: canvas asset not in game files)";
    case PlateReason::DecodeFailed: return "UI (not rendered: canvas could not be read)";
    case PlateReason::Unsupported: return "UI (not rendered: unsupported canvas layout)";
    case PlateReason::NoReceiver: return "UI (not rendered: no TextureOverride on this object)";
    case PlateReason::FontMissing: return "UI (not rendered: font missing)";
    case PlateReason::ChildMissing: return "UI (not rendered: child canvas missing)";
    case PlateReason::OverBudget: return "UI (not rendered: memory budget)";
    case PlateReason::Pending: return "UI (rendering\xE2\x80\xA6)";
    case PlateReason::UiOff: return "UI (not rendered: Game UI canvases off)";
    case PlateReason::DrawFailed: return "UI (not rendered: the graphics card refused it)";
    case PlateReason::Count: break;
    }
    return {};
}

PlateImage make_failure_plate(PlateReason reason, std::string_view detail, u32 width, u32 height, std::span<const u8> ui_font_ttf) {
    PlateImage img{width, height, std::vector<u8>(static_cast<std::size_t>(width) * height * 4)};
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            const bool edge = x == 0 || y == 0 || x + 1 == width || y + 1 == height;
            put(img, x, y, edge ? kBorder : ((x + y) % kHatchPeriod < kHatchWidth ? kHatch : kBackground));
        }

    stbtt_fontinfo font{};
    if (ui_font_ttf.empty() || width < 8 || height < 8
        || !stbtt_InitFont(&font, ui_font_ttf.data(), stbtt_GetFontOffsetForIndex(ui_font_ttf.data(), 0)))
        return img;

    std::vector<std::vector<u32>> lines{codepoints(plate_text(reason))};
    if (!detail.empty()) lines.push_back(codepoints(detail));
    const f32 usable_w = static_cast<f32>(width) * 0.9f;
    const f32 usable_h = static_cast<f32>(height) * 0.8f;
    f32 pixel_height = std::clamp(static_cast<f32>(height) / 8.f, 10.f, 48.f);
    pixel_height = std::min(pixel_height, usable_h / static_cast<f32>(lines.size()) / 1.25f);
    for (const std::vector<u32>& line : lines) {
        const f32 w = line_width(font, line, stbtt_ScaleForPixelHeight(&font, pixel_height));
        if (w > usable_w) pixel_height *= usable_w / w;
    }
    const f32 scale = stbtt_ScaleForPixelHeight(&font, pixel_height);
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&font, &ascent, &descent, &gap);
    const f32 line_h = static_cast<f32>(ascent - descent + gap) * scale;
    f32 baseline = (static_cast<f32>(height) - line_h * static_cast<f32>(lines.size())) * 0.5f + static_cast<f32>(ascent) * scale;
    for (const std::vector<u32>& line : lines) {
        draw_line(img, font, line, scale, (static_cast<f32>(width) - line_width(font, line, scale)) * 0.5f, baseline);
        baseline += line_h;
    }
    return img;
}

}  // namespace echo::render
