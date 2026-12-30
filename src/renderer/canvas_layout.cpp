#include <echo/renderer/canvas_layout.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace echo::render {
namespace {

using codecs::TtFont;
using codecs::TtGlyph;
using codecs::TtSize;
using codecs::UiCanvas;
using codecs::UiPrimitive;
using codecs::UiPrimType;
using gui::GuiPixelProgram;
using gui::GuiQuad;

constexpr f32 kVisibleAlpha = 1.1920929e-7f;   // RenderPrimitives skips a prim at or below FLT_EPSILON alpha
constexpr f32 kMaxSelectSize = 64.f;

template <class T, std::size_t N>
T read_at(const std::array<u8, N>& bytes, std::size_t offset) {
    T v{};
    std::memcpy(&v, bytes.data() + offset, sizeof(T));
    return v;
}

std::string hex_symbol(u64 symbol) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(symbol));
    return text;
}

void add_once(std::vector<std::string>& list, std::string entry) {
    if (std::find(list.begin(), list.end(), entry) == list.end()) list.push_back(std::move(entry));
}

std::vector<u32> codepoints_of(std::string_view s) {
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

// The advance TextInfo and the vertex builders add for a codepoint; a glyph the size lacks adds nothing.
f32 scaled_advance(const TtSize& size, f32 scale, u32 cp) {
    const TtGlyph* g = codecs::glyph(size, cp);
    return g != nullptr ? scale * static_cast<f32>(g->advance) : 0.f;
}

// GylphLeadsToNextLine measures from a space up to the next space, '\n' or the end, unwrapped.
f32 spaced_word_width(const std::vector<u32>& cps, std::size_t space, const TtSize& size, f32 scale) {
    f32 w = scaled_advance(size, scale, cps[space]);
    for (std::size_t i = space + 1; i < cps.size() && cps[i] != ' ' && cps[i] != '\n'; ++i) w += scaled_advance(size, scale, cps[i]);
    return w;
}

struct TextExtent { f32 width, height; };

// CTTFontSchema::TextInfo, the extent DrawText aligns the whole run by. Unwrapped: the
// first line, one line_step tall. Wrapped, with the game's quirks kept: the break test looks at the
// character after the current one, the pen is not reset at '\n', a segment no wider than the widest so
// far keeps accumulating, and breaks add no height.
TextExtent measure_text(const std::vector<u32>& cps, const TtSize& size, f32 scale, f32 line_step, bool wrap, f32 max_width) {
    f32 widest = 0.f, line = 0.f, height = 0.f, pen = 0.f;
    bool broke = false;
    for (std::size_t i = 0; i < cps.size(); ++i) {
        if (cps[i] == '\n') {
            broke = broke || line > widest;
            widest = std::max(widest, line);
            height += line_step;
            if (!wrap) break;
            line = 0.f;
            continue;
        }
        if (codecs::glyph(size, cps[i]) == nullptr) continue;
        const f32 advance = scaled_advance(size, scale, cps[i]);
        line += advance;
        if (!wrap || i + 1 == cps.size()) continue;
        pen += advance;
        if (cps[i + 1] == ' ' && pen + spaced_word_width(cps, i + 1, size, scale) > max_width) {
            pen = -advance;
            if (line > widest) {
                widest = line;
                line = 0.f;
                broke = true;
            }
        }
    }
    const f32 width = (widest < line || !broke) ? line : widest;
    const f32 last = (line == 0.f || !wrap) ? height : height + line_step;
    return {width, std::max(line_step, last)};
}

constexpr u32 kPrimNestedCanvas = 7;
constexpr u64 kUnsetChildCanvas = 0x3F8000003F800000ull;   // two floats of 1 where the symbol goes: 19 of the 29 stock children

// Where a player name's filler starts, also in "00 | WWWWWWWW" or before a line break; npos without one.
std::size_t name_filler_at(std::string_view text) { return text.find("WWWWWWWW"); }

constexpr std::string_view kSampleNames[] = {"Nova", "Comet", "Pixel", "Juno", "Rocket", "Luna", "Atlas", "Ziggy", "Orbit", "Maple"};

class Builder {
public:
    Builder(CanvasQuads& out, const CanvasFonts& fonts, const CanvasChildren& children, SampleNames names)
        : out_(out), fonts_(fonts), children_(children), sample_names_(names == SampleNames::Yes) {}

    // RenderPrimitives walks the prims in index order. A prim with +16 set is skipped together with the
    // prims after it whose parent index is at or past it (its subtree, in the stored order).
    void canvas(const UiCanvas& c, u32 depth) {
        path_.push_back(&c);
        const std::vector<std::array<f32, 4>> rects = codecs::ui_canvas_layout(c);
        u32 hidden_root = kNoPrim;
        for (std::size_t i = 0; i < c.prims.size(); ++i) {
            const UiPrimitive& p = c.prims[i];
            const u32 parent = static_cast<u32>(p.parent);
            if (hidden_root != kNoPrim && (parent == kNoPrim || parent < hidden_root)) hidden_root = kNoPrim;
            if (hidden_root == kNoPrim && read_at<u32>(p.unnamed, 16) != 0) hidden_root = static_cast<u32>(i);
            if (hidden_root != kNoPrim) continue;
            prim(c, p, rects[i].data(), depth);
        }
        path_.pop_back();
    }

private:
    struct TextStyle { f32 font_scale, msdf_range, msdf_scalefactor; };
    static constexpr u32 kNoPrim = 0xFFFFFFFFu;

    u32 texture_index(u64 symbol) {
        const auto it = std::find(out_.textures.begin(), out_.textures.end(), symbol);
        if (it != out_.textures.end()) return static_cast<u32>(it - out_.textures.begin());
        out_.textures.push_back(symbol);
        return static_cast<u32>(out_.textures.size() - 1);
    }

    void push(const GuiQuad& q, const TextStyle& style) {
        out_.pipeline_mask |= 1u << static_cast<u32>(q.program);
        const u32 at = static_cast<u32>(out_.quads.size());
        out_.quads.push_back(q);
        if (!out_.batches.empty()) {
            CanvasBatch& last = out_.batches.back();
            if (last.texture == q.texture && last.program == q.program && last.font_scale == style.font_scale
                && last.msdf_range == style.msdf_range && last.msdf_scalefactor == style.msdf_scalefactor) {
                ++last.count;
                return;
            }
        }
        out_.batches.push_back({at, 1, q.texture, q.program, style.font_scale, style.msdf_range, style.msdf_scalefactor});
    }

    void solid(const f32 rect[4], const f32 uv[4], u32 color, u64 texture) {
        GuiQuad q = gui::make_gui_quad(rect, uv, color, 0.f);
        q.texture = texture_index(texture);
        q.program = GuiPixelProgram::Sprite;
        push(q, {});
    }

    void prim(const UiCanvas& c, const UiPrimitive& p, const f32 rect[4], u32 depth) {
        const bool visible = p.rgba[3] > kVisibleAlpha;
        static constexpr f32 kFullUv[4]{0.f, 0.f, 1.f, 1.f};
        switch (p.type) {
        case static_cast<u32>(UiPrimType::Text):
            if (visible) text(c, p, rect);
            return;
        case static_cast<u32>(UiPrimType::Group):
            if (visible && p.resource == 0) solid(rect, kFullUv, gui::pack_gui_color(p.rgba), 0);   // DrawRect
            return;
        case static_cast<u32>(UiPrimType::Sprite):
            if (visible) solid(rect, p.uv, gui::pack_gui_color(p.rgba), p.resource);
            return;
        case static_cast<u32>(UiPrimType::ChildCanvas):
            if (visible && p.resource != 0 && p.resource != kUnsetChildCanvas) child(p.resource, rect, depth);
            return;
        case kPrimNestedCanvas:   // +120 holds the canvas, not a colour, so alpha does not hide it
            if (const u64 symbol = read_at<u64>(p.unnamed, 120); symbol != 0) nested(symbol, rect, depth);
            return;
        default:
            add_once(out_.skipped, "prim type " + std::to_string(p.type));
            return;
        }
    }

    void text(const UiCanvas& c, const UiPrimitive& p, const f32 rect[4]) {
        const TtFont* font = fonts_.font ? fonts_.font(p.resource) : nullptr;
        if (font == nullptr || font->sizes.empty()) {
            add_once(out_.missing, "font " + hex_symbol(p.resource));
            return;
        }
        std::string shown(codecs::text_of(c, p));
        if (const std::size_t at = sample_names_ ? name_filler_at(shown) : std::string::npos; at != std::string::npos)
            shown.replace(at, std::min(shown.find_first_not_of('W', at), shown.size()) - at, kSampleNames[names_shown_++ % std::size(kSampleNames)]);
        const std::vector<u32> cps = codepoints_of(shown);
        if (cps.empty()) return;

        const u32 font_size = p.font_size & 0xFFFFu;   // RenderPrimitives reads a u16 at +164
        const TtSize& size = canvas_text_size(*font, font_size);
        const f32 scale = static_cast<f32>(font_size) / static_cast<f32>(size.pixel_size);
        const f32 line_step = std::ceil(scale * static_cast<f32>(read_at<u32>(size.unnamed, 12)));
        const f32 baseline = std::ceil(scale * static_cast<f32>(size.line_height));
        const TextStyle style{scale, static_cast<f32>(read_at<u32>(font->header_unnamed, 24)),
                              read_at<f32>(font->header_unnamed, 20)};
        // DrawText's draw mode is 2 for the primary size and 1 for the others, and RenderSingleDraw's pipeline
        // entries are mode 1 gui_truetype_ps, mode 2 gui_mcsdf_ps [GIZMO_U3].
        const GuiPixelProgram program = size.primary != 0 ? GuiPixelProgram::Mcsdf : GuiPixelProgram::TrueType;

        const f32 rect_w = rect[2] - rect[0], rect_h = rect[3] - rect[1];
        const bool wrap = read_at<u32>(p.unnamed, 152) != 0;   // DrawText's wrap argument (RenderPrimitives reads +152)
        // DrawText places the run once from TextInfo's extent; every line, wrapped or authored, starts at x.
        const TextExtent extent = measure_text(cps, size, scale, line_step, wrap, rect_w);
        const f32 x = rect[0] + (rect_w - extent.width) * p.align[0];
        const f32 y = rect[1] + (rect_h - extent.height) * p.align[1];
        const f32 y_sign = rect_h > 0.f ? 1.f : (rect_h < 0.f ? -1.f : 0.f);

        const u32 color = gui::pack_gui_color(p.rgba);
        const u32 atlas = texture_index(size.atlas);
        const f32 inv_w = 1.f / static_cast<f32>(font->atlas_width), inv_h = 1.f / static_cast<f32>(font->atlas_height);
        f32 pen = x, base = y + baseline;
        for (std::size_t at = 0; at < cps.size(); ++at) {
            const u32 cp = cps[at];
            if (cp == '\n') {
                pen = x;
                // BuildTextVerticesWrapped tests the byte two past the '\n': a one-character last line stays up.
                if (!wrap || at + 2 < cps.size()) base += line_step;
                continue;
            }
            const TtGlyph* g = codecs::glyph(size, cp);
            if (g == nullptr) {
                char name[48];
                std::snprintf(name, sizeof name, "glyph U+%04X in font %s", cp, hex_symbol(p.resource).c_str());
                add_once(out_.missing, name);
                continue;
            }
            // GylphLeadsToNextLine at a space: the space and the word after it would cross the rect's right edge.
            if (wrap && cp == ' ' && pen + spaced_word_width(cps, at, size, scale) > rect[2]) {
                pen = x - scale * static_cast<f32>(g->advance);
                base += line_step;
            }
            const f32 x0 = pen + scale * static_cast<f32>(g->bearing[0]);
            const f32 x1 = x0 + scale * static_cast<f32>(g->quad_size[0]);
            const f32 top = base - scale * y_sign * static_cast<f32>(g->bearing[1]);
            const f32 bottom = top + scale * y_sign * static_cast<f32>(g->quad_size[1]);
            const f32 u0 = static_cast<f32>(g->atlas_pos[0]) * inv_w, v0 = static_cast<f32>(g->atlas_pos[1]) * inv_h;
            const f32 u1 = static_cast<f32>(g->atlas_pos[0] + g->size[0]) * inv_w;
            const f32 v1 = static_cast<f32>(g->atlas_pos[1] + g->size[1]) * inv_h;
            const f32 slice = static_cast<f32>(read_at<i32>(g->unnamed, 24));

            // BuildTextVertices' corners: (x0, bottom) (x0, top) (x1, top) (x1, bottom).
            GuiQuad q{};
            const f32 xs[4]{x0, x0, x1, x1}, ys[4]{bottom, top, top, bottom};
            const f32 us[4]{u0, u0, u1, u1}, vs[4]{v1, v0, v0, v1};
            for (u32 i = 0; i < gui::kVerticesPerQuad; ++i) {
                gui::GuiVertex& v = q.corners[i];
                v.position[0] = xs[i];
                v.position[1] = ys[i];
                v.atlas_extents[0] = static_cast<f32>(g->size[0]);
                v.atlas_extents[1] = static_cast<f32>(g->size[1]);
                v.uv[0] = us[i];
                v.uv[1] = vs[i];
                v.uv[2] = slice;
                v.color = color;
                v.extents[0] = u0;
                v.extents[1] = v0;
                v.extents[2] = u1;
                v.extents[3] = v1;
            }
            q.texture = atlas;
            q.program = program;
            push(q, style);
            pen += scale * static_cast<f32>(g->advance);
        }
    }

    const UiCanvas* resolve_child(u64 symbol, u32 depth) {
        const UiCanvas* c = children_.canvas ? children_.canvas(symbol) : nullptr;
        if (c == nullptr) {
            add_once(out_.missing, "child canvas " + hex_symbol(symbol));
            return nullptr;
        }
        if (std::find(path_.begin(), path_.end(), c) != path_.end()) {
            add_once(out_.missing, "child canvas " + hex_symbol(symbol) + " (cycle)");
            return nullptr;
        }
        if (depth + 1 > kCanvasMaxDepth) {
            add_once(out_.missing, "child canvas " + hex_symbol(symbol) + " (deeper than " + std::to_string(kCanvasMaxDepth) + ")");
            return nullptr;
        }
        if (c->status != codecs::UiDecodeStatus::Honest || c->width == 0 || c->height == 0) {
            add_once(out_.missing, "child canvas " + hex_symbol(symbol) + " (unsupported)");
            return nullptr;
        }
        return c;
    }

    void child(u64 symbol, const f32 rect[4], u32 depth) {
        if (const UiCanvas* c = resolve_child(symbol, depth)) placed(*c, rect, depth + 1);
    }

    // RenderPrimitives' type 7 draws a child instance, made from the canvas at +120, at that
    // canvas's own authored size with its origin at the prim rect's top-left, clipped to the child's bounds
    // Unlike type 8 nothing is scaled to the rect.
    void nested(u64 symbol, const f32 rect[4], u32 depth) {
        const UiCanvas* c = resolve_child(symbol, depth);
        if (c == nullptr) return;
        const std::size_t first_quad = out_.quads.size();
        canvas(*c, depth + 1);
        const std::array<f32, 2> size = canvas_authored_size(*c);
        const f32 box[4]{rect[0], rect[1], rect[0] + size[0], rect[1] + size[1]};
        for (std::size_t i = first_quad; i < out_.quads.size(); ++i) {
            for (gui::GuiVertex& v : out_.quads[i].corners) {
                v.position[0] += rect[0];
                v.position[1] += rect[1];
            }
            clip_quad(out_.quads[i], box);
        }
    }

    // Clipped quads stay in place at zero area, so the batches' ranges still hold.
    static void clip_quad(gui::GuiQuad& q, const f32 box[4]) {
        f32 lo[2]{q.corners[0].position[0], q.corners[0].position[1]}, hi[2]{lo[0], lo[1]};
        for (const gui::GuiVertex& v : q.corners)
            for (int a = 0; a < 2; ++a) {
                lo[a] = std::min(lo[a], v.position[a]);
                hi[a] = std::max(hi[a], v.position[a]);
            }
        if (lo[0] >= box[0] && lo[1] >= box[1] && hi[0] <= box[2] && hi[1] <= box[3]) return;
        // Layout quads are axis-aligned with uv linear along each axis: find the corner at each extreme pair.
        const gui::GuiQuad src = q;
        auto corner = [&](bool right, bool bottom) -> const gui::GuiVertex& {
            for (const gui::GuiVertex& v : src.corners)
                if ((v.position[0] == (right ? hi[0] : lo[0])) && (v.position[1] == (bottom ? hi[1] : lo[1]))) return v;
            return src.corners[0];
        };
        const gui::GuiVertex& c00 = corner(false, false);
        const gui::GuiVertex& c10 = corner(true, false);
        const gui::GuiVertex& c01 = corner(false, true);
        const gui::GuiVertex& c11 = corner(true, true);
        for (gui::GuiVertex& v : q.corners) {
            const f32 x = std::min(std::max(v.position[0], box[0]), box[2]);
            const f32 y = std::min(std::max(v.position[1], box[1]), box[3]);
            const f32 s = hi[0] > lo[0] ? (x - lo[0]) / (hi[0] - lo[0]) : 0.f;
            const f32 t = hi[1] > lo[1] ? (y - lo[1]) / (hi[1] - lo[1]) : 0.f;
            for (int k = 0; k < 2; ++k) {
                const f32 top = c00.uv[k] + (c10.uv[k] - c00.uv[k]) * s;
                const f32 bottom = c01.uv[k] + (c11.uv[k] - c01.uv[k]) * s;
                v.uv[k] = top + (bottom - top) * t;
            }
            v.position[0] = x;
            v.position[1] = y;
        }
    }

public:
    // Lays `c` out at its authored size and scales the result onto `rect`.
    void placed(const UiCanvas& c, const f32 rect[4], u32 depth) {
        const std::size_t first_quad = out_.quads.size(), first_batch = out_.batches.size();
        canvas(c, depth);

        const std::array<f32, 2> authored = canvas_authored_size(c);
        const f32 sx = (rect[2] - rect[0]) / authored[0];
        const f32 sy = (rect[3] - rect[1]) / authored[1];
        for (std::size_t i = first_quad; i < out_.quads.size(); ++i)
            for (gui::GuiVertex& v : out_.quads[i].corners) {
                v.position[0] = rect[0] + v.position[0] * sx;
                v.position[1] = rect[1] + v.position[1] * sy;
            }
        for (std::size_t i = first_batch; i < out_.batches.size(); ++i) out_.batches[i].font_scale *= sx;
    }

    CanvasQuads&          out_;
    const CanvasFonts&    fonts_;
    const CanvasChildren& children_;
    bool                  sample_names_{};
    std::size_t           names_shown_{};
    std::vector<const UiCanvas*> path_;
};

f32 srgb_to_linear(f32 c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
f32 linear_to_srgb(f32 c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f; }

struct Rgba { f32 r, g, b, a; };

Rgba sample_bilinear(const TexelImage& t, f32 u, f32 v) {
    const f32 fx = u * static_cast<f32>(t.width) - 0.5f, fy = v * static_cast<f32>(t.height) - 0.5f;
    const i32 x0 = static_cast<i32>(std::floor(fx)), y0 = static_cast<i32>(std::floor(fy));
    const f32 tx = fx - static_cast<f32>(x0), ty = fy - static_cast<f32>(y0);
    auto texel = [&](i32 x, i32 y) {
        x = std::clamp(x, 0, static_cast<i32>(t.width) - 1);
        y = std::clamp(y, 0, static_cast<i32>(t.height) - 1);
        const u8* s = &t.rgba[(static_cast<std::size_t>(y) * t.width + static_cast<std::size_t>(x)) * 4];
        Rgba c{s[0] / 255.f, s[1] / 255.f, s[2] / 255.f, s[3] / 255.f};
        if (t.srgb) c = {srgb_to_linear(c.r), srgb_to_linear(c.g), srgb_to_linear(c.b), c.a};
        return c;
    };
    const Rgba a = texel(x0, y0), b = texel(x0 + 1, y0), c = texel(x0, y0 + 1), d = texel(x0 + 1, y0 + 1);
    auto mix = [&](f32 p, f32 q, f32 r, f32 s) { return (p * (1 - tx) + q * tx) * (1 - ty) + (r * (1 - tx) + s * tx) * ty; };
    return {mix(a.r, b.r, c.r, d.r), mix(a.g, b.g, c.g, d.g), mix(a.b, b.b, c.b, d.b), mix(a.a, b.a, c.a, d.a)};
}

}  // namespace

std::array<f32, 2> canvas_authored_size(const UiCanvas& canvas) noexcept { return codecs::ui_canvas_authored_size(canvas); }

const TtSize& canvas_text_size(const TtFont& font, u32 font_size) noexcept {
    const f32 wanted = std::min(static_cast<f32>(font_size), kMaxSelectSize);
    for (std::size_t i = 1; i < font.sizes.size(); ++i)
        if (static_cast<f32>(font.sizes[i].pixel_size) >= wanted) return font.sizes[i];
    return font.sizes.front();
}

Result<CanvasQuads> layout_canvas(const UiCanvas& canvas, const CanvasFonts& fonts, const CanvasChildren& children, SampleNames names) {
    if (canvas.status != codecs::UiDecodeStatus::Honest) {
        Diagnostic d;
        d.severity = Severity::Warning;
        d.code = "CANVAS.UNSUPPORTED";
        d.message = "The canvas is not laid out: " + (canvas.status_reason.empty() ? std::string("its layout is not supported") : canvas.status_reason);
        d.subject = "CUICanvasResourceWin10";
        return Result<CanvasQuads>(std::vector<Diagnostic>{std::move(d)});
    }
    CanvasQuads out;
    out.width = canvas.width;
    out.height = canvas.height;
    out.pixel_format = kCanvasPixelFormat;
    out.header_mode = read_at<u32>(canvas.header_unnamed, 28);
    out.facing = read_at<u32>(canvas.header_unnamed, 32);
    const std::array<f32, 2> authored = canvas_authored_size(canvas);
    out.authored[0] = authored[0];
    out.authored[1] = authored[1];
    out.pivot[0] = read_at<f32>(canvas.header_unnamed, 68);
    out.pivot[1] = read_at<f32>(canvas.header_unnamed, 72);
    const f32 rt[4]{0.f, 0.f, static_cast<f32>(canvas.width), static_cast<f32>(canvas.height)};
    Builder(out, fonts, children, names).placed(canvas, rt, 0);
    return Result<CanvasQuads>(std::move(out));
}

const TexelImage& missing_texture_image() {
    static const TexelImage image = [] {
        TexelImage t{16, 16, false, std::vector<u8>(16 * 16 * 4)};
        for (u32 y = 0; y < 16; ++y)
            for (u32 x = 0; x < 16; ++x) {
                const u8 on = ((x / 4) + (y / 4)) % 2 == 0 ? 255 : 0;
                u8* p = &t.rgba[(static_cast<std::size_t>(y) * 16 + x) * 4];
                p[0] = on, p[1] = 0, p[2] = on, p[3] = 255;
            }
        return t;
    }();
    return image;
}

std::vector<u8> rasterize_canvas_reference(const CanvasQuads& quads, const CanvasTexels& texels) {
    const u32 w = quads.width, h = quads.height;
    std::vector<Rgba> target(static_cast<std::size_t>(w) * h, Rgba{0, 0, 0, 0});
    const TexelImage white{1, 1, false, {255, 255, 255, 255}};
    for (const CanvasBatch& batch : quads.batches) {
        const u64 symbol = quads.textures[batch.texture];
        const TexelImage* found = symbol != 0 && texels.texture ? texels.texture(symbol) : nullptr;
        const TexelImage& tex = found != nullptr ? *found : symbol == 0 ? white : missing_texture_image();
        const f32 px_range = batch.msdf_range * batch.font_scale;
        for (u32 qi = batch.first; qi < batch.first + batch.count; ++qi) {
            const gui::GuiQuad& q = quads.quads[qi];
            // Every canvas quad is axis-aligned: corner 0 and corner 2 are opposite.
            const gui::GuiVertex& a = q.corners[0];
            const gui::GuiVertex& c = q.corners[2];
            const f32 qx0 = std::min(a.position[0], c.position[0]), qx1 = std::max(a.position[0], c.position[0]);
            const f32 qy0 = std::min(a.position[1], c.position[1]), qy1 = std::max(a.position[1], c.position[1]);
            if (qx1 <= qx0 || qy1 <= qy0) continue;
            const i32 px0 = std::max(0, static_cast<i32>(std::ceil(qx0 - 0.5f)));
            const i32 px1 = std::min(static_cast<i32>(w), static_cast<i32>(std::ceil(qx1 - 0.5f)));
            const i32 py0 = std::max(0, static_cast<i32>(std::ceil(qy0 - 0.5f)));
            const i32 py1 = std::min(static_cast<i32>(h), static_cast<i32>(std::ceil(qy1 - 0.5f)));
            const Rgba color{srgb_to_linear((a.color & 0xFF) / 255.f), srgb_to_linear(((a.color >> 8) & 0xFF) / 255.f),
                             srgb_to_linear(((a.color >> 16) & 0xFF) / 255.f), ((a.color >> 24) & 0xFF) / 255.f};
            for (i32 y = py0; y < py1; ++y)
                for (i32 x = px0; x < px1; ++x) {
                    const f32 tx = (static_cast<f32>(x) + 0.5f - a.position[0]) / (c.position[0] - a.position[0]);
                    const f32 ty = (static_cast<f32>(y) + 0.5f - a.position[1]) / (c.position[1] - a.position[1]);
                    const f32 u = a.uv[0] + (c.uv[0] - a.uv[0]) * tx, v = a.uv[1] + (c.uv[1] - a.uv[1]) * ty;
                    const Rgba s = sample_bilinear(tex, u, v);
                    Rgba src{};
                    switch (batch.program) {
                    case GuiPixelProgram::TrueType: src = {color.r, color.g, color.b, color.a * s.r}; break;
                    case GuiPixelProgram::Mcsdf: {
                        const f32 coverage = std::clamp((s.r - 0.5f) * px_range + 0.5f, 0.f, 1.f);
                        src = {color.r, color.g, color.b, color.a * coverage};
                        break;
                    }
                    default: src = {s.r * color.r, s.g * color.g, s.b * color.b, s.a * color.a}; break;
                    }
                    if (src.a < gui::kDiscardAlpha) continue;
                    Rgba& d = target[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)];
                    d = {src.r * src.a + d.r * (1 - src.a), src.g * src.a + d.g * (1 - src.a), src.b * src.a + d.b * (1 - src.a),
                         src.a + d.a * (1 - src.a)};
                }
        }
    }
    std::vector<u8> rgba(target.size() * 4);
    for (std::size_t i = 0; i < target.size(); ++i) {
        const Rgba& t = target[i];
        rgba[i * 4 + 0] = static_cast<u8>(std::clamp(linear_to_srgb(t.r), 0.f, 1.f) * 255.f + 0.5f);
        rgba[i * 4 + 1] = static_cast<u8>(std::clamp(linear_to_srgb(t.g), 0.f, 1.f) * 255.f + 0.5f);
        rgba[i * 4 + 2] = static_cast<u8>(std::clamp(linear_to_srgb(t.b), 0.f, 1.f) * 255.f + 0.5f);
        rgba[i * 4 + 3] = static_cast<u8>(std::clamp(t.a, 0.f, 1.f) * 255.f + 0.5f);
    }
    return rgba;
}

}  // namespace echo::render
