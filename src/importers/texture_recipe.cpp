// MATED P2: texture recipes evaluated to pixels on the CPU, and the per-texel primitives the Quest conversions share.
#include <echo/importers/texture_recipe.hpp>

#include <echo/codecs/bc_encoder.hpp>
#include <echo/foundation/worker_pool.hpp>

#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdio>
#include <map>

namespace echo::importers {
namespace {

using detail::RecipeMutant;

constexpr u32         kBandRows = 64;
constexpr u32         kMinSide = 4;   // one BC block
constexpr u32         kDefaultSide = 1024;
constexpr std::size_t kSourceCacheBytes = std::size_t{256} << 20;
// Height 1 rises over an eighth of the map: the slope is per UV, so the 512 px proxy and the full map look alike.
constexpr f32 kHeightRelief = 1.f / 8.f;

Diagnostic blocking(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), "texture_recipe", {}};
}
Status refuse(std::string code, std::string message) { return Status(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))}); }

f32 clamp01(f32 v) { return std::clamp(v, 0.f, 1.f); }
f32 luminance(const f32* t) { return 0.2126f * t[0] + 0.7152f * t[1] + 0.0722f * t[2]; }
// Unclamped above 1, so Glow keeps HDR values through a round trip.
f32 to_linear(f32 c) {
    c = std::max(c, 0.f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
f32 to_display(f32 c) {
    c = std::max(c, 0.f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}
void rgb_to_linear(f32* t) {
    for (int c = 0; c < 3; ++c) t[c] = to_linear(t[c]);
}
void rgb_to_display(f32* t) {
    for (int c = 0; c < 3; ++c) t[c] = to_display(t[c]);
}

template <class F>
void blend_each(std::span<f32> below, std::span<const f32> layer, std::span<const f32> weight, F f) {
    for (std::size_t i = 0; i < weight.size(); ++i) {
        const f32  w = weight[i];
        f32*       b = &below[i * 4];
        const f32* a = &layer[i * 4];
        for (int c = 0; c < 4; ++c) b[c] += (f(b[c], a[c]) - b[c]) * w;
    }
}

// The one implementation of the section 4.2 blend table; sizes are the caller's to check.
void blend_unchecked(BlendOp op, std::span<f32> below, std::span<const f32> layer, std::span<const f32> weight) {
    switch (op) {
        case BlendOp::Normal: blend_each(below, layer, weight, [](f32, f32 a) { return a; }); break;
        case BlendOp::Multiply: blend_each(below, layer, weight, [](f32 b, f32 a) { return b * a; }); break;
        case BlendOp::Screen: blend_each(below, layer, weight, [](f32 b, f32 a) { return 1.f - (1.f - b) * (1.f - a); }); break;
        case BlendOp::Overlay:
            blend_each(below, layer, weight, [](f32 b, f32 a) { return b < .5f ? 2.f * b * a : 1.f - 2.f * (1.f - b) * (1.f - a); });
            break;
        case BlendOp::Add: blend_each(below, layer, weight, [](f32 b, f32 a) { return b + a; }); break;
        case BlendOp::Subtract: blend_each(below, layer, weight, [](f32 b, f32 a) { return std::max(b - a, 0.f); }); break;
        case BlendOp::Darken: blend_each(below, layer, weight, [](f32 b, f32 a) { return std::min(b, a); }); break;
        case BlendOp::Lighten: blend_each(below, layer, weight, [](f32 b, f32 a) { return std::max(b, a); }); break;
    }
}

// ── Validation. Paths are the JSON paths recipe_from_json uses.

struct Problems {
    std::vector<Diagnostic> found;
    void args(const std::string& path, const std::string& what) { found.push_back(blocking("MAT.RECIPE.ARGS", path + ": " + what)); }
    void limit(const std::string& path, const std::string& what) { found.push_back(blocking("MAT.RECIPE.LIMIT", path + ": " + what)); }
};

std::string number(double v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", v);
    return text;
}

void check_range(Problems& p, const std::string& path, f32 v, f32 lo, f32 hi) {
    if (!std::isfinite(v)) p.args(path, "is not a finite number");
    else if (v < lo || v > hi) p.args(path, number(v) + " is outside " + number(lo) + " to " + number(hi));
}

bool is_sha256_hex(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool is_pot(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

void check_source(Problems& p, const RecipeSource& s, const std::string& path) {
    if (u8(s.kind) > u8(SourceKind::StockMap)) p.args(path + ".kind", "is not a source kind");
    if (s.kind == SourceKind::Image && !is_sha256_hex(s.image)) p.args(path + ".image", "must be the 64-digit lowercase sha256 of a stored image");
    if (s.kind == SourceKind::StockMap && s.stock_texture == 0) p.args(path + ".stock_texture", "names no game texture");
    for (int c = 0; c < 4; ++c) {
        const f32 hi = c == 3 ? 1.f : 16.f;
        check_range(p, path + ".a[" + std::to_string(c) + "]", s.a[c], 0.f, hi);
        check_range(p, path + ".b[" + std::to_string(c) + "]", s.b[c], 0.f, hi);
    }
    check_range(p, path + ".angle_deg", s.angle_deg, -360.f, 360.f);
    const bool cells = s.kind == SourceKind::Noise || s.kind == SourceKind::Checker;
    check_range(p, path + ".scale", s.scale, cells ? 1.f : -1e6f, cells ? 256.f : 1e6f);
    if (s.octaves < 1 || s.octaves > 8) p.args(path + ".octaves", std::to_string(s.octaves) + " is outside 1 to 8");
    check_range(p, path + ".roughness", s.roughness, 0.f, 1.f);
    if (s.repeat_u < 1 || s.repeat_u > 64) p.args(path + ".repeat_u", std::to_string(s.repeat_u) + " is outside 1 to 64");
    if (s.repeat_v < 1 || s.repeat_v > 64) p.args(path + ".repeat_v", std::to_string(s.repeat_v) + " is outside 1 to 64");
    if (s.rotate90 > 3) p.args(path + ".rotate90", std::to_string(s.rotate90) + " is outside 0 to 3");
    check_range(p, path + ".brightness", s.brightness, -1.f, 1.f);
    check_range(p, path + ".contrast", s.contrast, -1.f, 1.f);
    check_range(p, path + ".saturation", s.saturation, -1.f, 1.f);
    check_range(p, path + ".hue_deg", s.hue_deg, -360.f, 360.f);
    check_range(p, path + ".gamma", s.gamma, .1f, 10.f);
    if (s.tint)
        for (int c = 0; c < 3; ++c) check_range(p, path + ".tint[" + std::to_string(c) + "]", (*s.tint)[c], 0.f, 16.f);
}

// ── Source evaluation.

struct SourceKey {
    SourceKind  kind{};
    std::string image;
    u64         stock{};
    u32         width{}, height{};
    auto operator<=>(const SourceKey&) const = default;
};

struct CachedSource {
    RecipeImage image;
    u64         used{};
    bool        stretched{};   // the fetched image's aspect differs from the one asked for
};

struct SourcePlan {
    const RecipeSource* src{};
    const RecipeImage*  image{};      // Image and StockMap
    bool                linear{};     // wanted in linear light: a colour layer of a Colour or Glow recipe
    bool                adjust{};     // a colour adjustment is set; adjustments act on display values
    std::array<f32, 4>  flat_a{}, flat_b{};   // Solid and Checker: final texels
    f32                 grad_du{}, grad_dv{};
    std::array<f32, 9>  hue{};
};

struct LayerPlan {
    SourcePlan colour, mask;
    bool       masked{};
    BlendOp    blend{};
    f32        opacity{};
};

struct BandBuffers {
    std::vector<f32> layer, mask, weight;
};

u32 wrap(i64 i, u32 n) {
    const i64 m = i % i64(n);
    return u32(m < 0 ? m + n : m);
}

void sample(const RecipeImage& img, f32 su, f32 sv, f32* t) {
    const f32 x = su * f32(img.width) - .5f, y = sv * f32(img.height) - .5f;
    const f32 x0f = std::floor(x), y0f = std::floor(y);
    const f32 fx = x - x0f, fy = y - y0f;
    const u32 x0 = wrap(i64(x0f), img.width), x1 = wrap(i64(x0f) + 1, img.width);
    const u32 y0 = wrap(i64(y0f), img.height), y1 = wrap(i64(y0f) + 1, img.height);
    const f32* p00 = &img.rgba[(std::size_t(y0) * img.width + x0) * 4];
    const f32* p10 = &img.rgba[(std::size_t(y0) * img.width + x1) * 4];
    const f32* p01 = &img.rgba[(std::size_t(y1) * img.width + x0) * 4];
    const f32* p11 = &img.rgba[(std::size_t(y1) * img.width + x1) * 4];
    for (int c = 0; c < 4; ++c) {
        const f32 top = p00[c] + (p10[c] - p00[c]) * fx;
        const f32 bottom = p01[c] + (p11[c] - p01[c]) * fx;
        t[c] = top + (bottom - top) * fy;
    }
}

u32 lattice_hash(u32 x, u32 y, u32 seed) {
    u32 h = (x * 0x8da6b343u) ^ (y * 0xd8163841u) ^ (seed * 0xcb1ab31fu);
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}

f32 lattice(u32 x, u32 y, u32 seed, u32 octave) {
    if (detail::g_recipe_mutant == RecipeMutant::NoiseFloatHash) {
        const f32 s = std::sin(f32(x) * 12.9898f + f32(y) * 78.233f + f32(seed + octave) * 37.719f) * 43758.5453f;
        return s - std::floor(s);
    }
    return f32(lattice_hash(x, y, seed + octave * 0x9e3779b9u) >> 8) * (1.f / 16777216.f);
}

f32 fade(f32 t) { return t * t * t * (t * (t * 6.f - 15.f) + 10.f); }

// Fractal value noise, tiling: octave o has (scale << o) lattice cells across, wrapped.
f32 fractal_noise(const RecipeSource& s, f32 u, f32 v) {
    const u32 cells = u32(std::lround(s.scale));
    f32 sum = 0.f, norm = 0.f, amplitude = 1.f;
    for (u32 o = 0; o < s.octaves; ++o) {
        const u32 period = cells << o;
        const f32 x = u * f32(period), y = v * f32(period);
        const f32 x0f = std::floor(x), y0f = std::floor(y);
        const u32 x0 = u32(x0f) % period, y0 = u32(y0f) % period;
        const u32 x1 = (x0 + 1) % period, y1 = (y0 + 1) % period;
        const f32 sx = fade(x - x0f), sy = fade(y - y0f);
        const f32 top = lattice(x0, y0, s.seed, o) + (lattice(x1, y0, s.seed, o) - lattice(x0, y0, s.seed, o)) * sx;
        const f32 bottom = lattice(x0, y1, s.seed, o) + (lattice(x1, y1, s.seed, o) - lattice(x0, y1, s.seed, o)) * sx;
        sum += (top + (bottom - top) * sy) * amplitude;
        norm += amplitude;
        amplitude *= s.roughness;
    }
    return sum / norm;
}

// Repeat, flip, then quarter turns counter-clockwise: where the source is read for the map's (u, v).
void source_uv(const RecipeSource& s, f32 u, f32 v, f32& su, f32& sv) {
    su = u * f32(s.repeat_u);
    sv = v * f32(s.repeat_v);
    su -= std::floor(su);
    sv -= std::floor(sv);
    if (s.flip_u) su = 1.f - su;
    if (s.flip_v) sv = 1.f - sv;
    const f32 u0 = su;
    switch (s.rotate90 & 3u) {
        case 1: su = 1.f - sv, sv = u0; break;
        case 2: su = 1.f - su, sv = 1.f - sv; break;
        case 3: su = sv, sv = 1.f - u0; break;
        default: break;
    }
}

void adjust_display(const SourcePlan& p, f32* t) {
    const RecipeSource& s = *p.src;
    if (s.brightness != 0.f)
        for (int c = 0; c < 3; ++c) t[c] += s.brightness;
    if (s.contrast != 0.f)
        for (int c = 0; c < 3; ++c) t[c] = (t[c] - .5f) * (1.f + s.contrast) + .5f;
    if (s.saturation != 0.f) {
        const f32 l = luminance(t);
        for (int c = 0; c < 3; ++c) t[c] = l + (t[c] - l) * (1.f + s.saturation);
    }
    if (s.hue_deg != 0.f) {
        const f32 r = t[0], g = t[1], b = t[2];
        for (int c = 0; c < 3; ++c) t[c] = p.hue[c * 3] * r + p.hue[c * 3 + 1] * g + p.hue[c * 3 + 2] * b;
    }
    for (int c = 0; c < 3; ++c) {
        f32 v = std::max(t[c], 0.f);
        if (s.gamma != 1.f) v = std::pow(v, 1.f / s.gamma);
        if (s.tint) v *= (*s.tint)[c];
        if (s.invert) v = std::max(1.f - v, 0.f);
        t[c] = v;
    }
}

// `display`: t holds display values (a generator's colours, or any value of a raw plan).
void finish(const SourcePlan& p, bool display, f32* t) {
    if (p.adjust) {
        if (!display) rgb_to_display(t);
        adjust_display(p, t);
        display = true;
    }
    if (p.linear && display) rgb_to_linear(t);
}

void mix(const RecipeSource& s, f32 k, f32* t) {
    for (int c = 0; c < 4; ++c) t[c] = s.a[c] + (s.b[c] - s.a[c]) * k;
}

// The source's texels for rows [y0, y1) of a width x height map, into `out` (RGBA, band-relative).
void eval_source(const SourcePlan& p, u32 width, u32 height, u32 y0, u32 y1, f32* out) {
    const RecipeSource& s = *p.src;
    for (u32 y = y0; y < y1; ++y) {
        const f32 v = (f32(y) + .5f) / f32(height);
        f32* row = out + std::size_t(y - y0) * width * 4;
        for (u32 x = 0; x < width; ++x) {
            f32* t = row + std::size_t(x) * 4;
            if (s.kind == SourceKind::Solid) {
                std::copy(p.flat_a.begin(), p.flat_a.end(), t);
                continue;
            }
            f32 su, sv;
            source_uv(s, (f32(x) + .5f) / f32(width), v, su, sv);
            switch (s.kind) {
                case SourceKind::Checker: {
                    const u32 cells = u32(std::lround(s.scale));
                    const u32 cx = std::min(u32(su * f32(cells)), cells - 1), cy = std::min(u32(sv * f32(cells)), cells - 1);
                    const std::array<f32, 4>& c = ((cx + cy) & 1u) ? p.flat_b : p.flat_a;
                    std::copy(c.begin(), c.end(), t);
                    continue;
                }
                case SourceKind::LinearGradient:
                    mix(s, clamp01(.5f + (su - .5f) * p.grad_du + (sv - .5f) * p.grad_dv), t);
                    finish(p, true, t);
                    break;
                case SourceKind::RadialGradient:
                    mix(s, std::min(std::sqrt((su - .5f) * (su - .5f) + (sv - .5f) * (sv - .5f)) * 2.f, 1.f), t);
                    finish(p, true, t);
                    break;
                case SourceKind::Noise:
                    mix(s, fractal_noise(s, su, sv), t);
                    finish(p, true, t);
                    break;
                case SourceKind::Image:
                case SourceKind::StockMap:
                    sample(*p.image, su, sv, t);
                    finish(p, !p.linear, t);
                    break;
                case SourceKind::Solid: break;
            }
        }
    }
}

// Area-weighted box filter down to width x height (each no larger than the input's).
RecipeImage box_down(const RecipeImage& in, u32 width, u32 height) {
    const auto axis = [](u32 src, u32 dst, u32 o, auto&& tap) {
        const double scale = double(src) / double(dst), a = o * scale, b = (o + 1) * scale;
        for (u32 i = u32(a); i < src && i < b; ++i) {
            const double cover = std::min(b, double(i + 1)) - std::max(a, double(i));
            if (cover > 0) tap(i, f32(cover / scale));
        }
    };
    RecipeImage across{width, in.height, std::vector<f32>(std::size_t(width) * in.height * 4)};
    for (u32 y = 0; y < in.height; ++y)
        for (u32 o = 0; o < width; ++o) {
            f32* dst = &across.rgba[(std::size_t(y) * width + o) * 4];
            axis(in.width, width, o, [&](u32 i, f32 w) {
                const f32* src = &in.rgba[(std::size_t(y) * in.width + i) * 4];
                for (int c = 0; c < 4; ++c) dst[c] += w * src[c];
            });
        }
    RecipeImage out{width, height, std::vector<f32>(std::size_t(width) * height * 4)};
    for (u32 o = 0; o < height; ++o)
        axis(in.height, height, o, [&](u32 i, f32 w) {
            const f32* src = &across.rgba[std::size_t(i) * width * 4];
            f32*       dst = &out.rgba[std::size_t(o) * width * 4];
            for (std::size_t k = 0; k < std::size_t(width) * 4; ++k) dst[k] += w * src[k];
        });
    return out;
}

u32 pot_at_least(u32 v) {
    u32 p = 1;
    while (p < v && p < kRecipeMaxSide) p <<= 1;
    return p;
}

u32 ceil_div(u32 a, u32 b) { return (a + b - 1) / b; }

std::string source_missing(const std::string& path, const RecipeSource& s) {
    if (s.kind == SourceKind::Image) return path + ": the image " + s.image.substr(0, 12) + "... is not in the project's sources";
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(s.stock_texture));
    return path + ": the game texture " + text + " could not be read";
}

}  // namespace

struct RecipeScratch::Impl {
    std::map<SourceKey, CachedSource>         cache;
    std::size_t                               cache_bytes{};
    u64                                       clock{};
    std::map<std::string, std::array<u32, 2>> native;   // Image sha -> its own size
    std::vector<BandBuffers>                  bands;
    std::vector<f32>                          heights;
    std::vector<LayerPlan>                    layers;
    std::array<SourcePlan, 4>                 surface{};
    std::array<bool, 4>                       surface_set{};
    SourcePlan                                normal_base{};
    bool                                      has_normal_base{};

    void make_room(std::size_t incoming) {
        while (cache_bytes + incoming > kSourceCacheBytes) {
            auto oldest = cache.end();
            for (auto it = cache.begin(); it != cache.end(); ++it)
                if (it->second.used < clock && (oldest == cache.end() || it->second.used < oldest->second.used)) oldest = it;
            if (oldest == cache.end()) return;   // the rest is in use by this evaluation
            cache_bytes -= oldest->second.image.rgba.capacity() * sizeof(f32);
            cache.erase(oldest);
        }
    }

    const RecipeImage* insert(SourceKey key, RecipeImage image, bool stretched) {
        for (f32& v : image.rgba)
            if (!std::isfinite(v)) v = 0.f;
        if (auto old = cache.find(key); old != cache.end()) {
            cache_bytes -= old->second.image.rgba.capacity() * sizeof(f32);
            cache.erase(old);
        }
        const std::size_t bytes = image.rgba.capacity() * sizeof(f32);
        make_room(bytes);
        cache_bytes += bytes;
        return &cache.emplace(std::move(key), CachedSource{std::move(image), clock, stretched}).first->second.image;
    }
};

RecipeScratch::RecipeScratch() : impl_(std::make_unique<Impl>()) {}
RecipeScratch::~RecipeScratch() = default;
std::size_t RecipeScratch::bytes_reserved() const noexcept {
    std::size_t floats = impl_->heights.capacity();
    for (const BandBuffers& b : impl_->bands) floats += b.layer.capacity() + b.mask.capacity() + b.weight.capacity();
    return impl_->cache_bytes + floats * sizeof(f32);
}

Status blend_pixels(BlendOp op, std::span<f32> below, std::span<const f32> layer, std::span<const f32> weight) {
    if (below.size() % 4 != 0 || layer.size() != below.size() || weight.size() * 4 != below.size())
        return refuse("E_ARGS", "blend_pixels: below (" + std::to_string(below.size()) + " floats), layer (" + std::to_string(layer.size())
                                    + ") and weight (" + std::to_string(weight.size()) + ", one per texel) do not describe the same texels");
    if (u8(op) > u8(BlendOp::Lighten)) return refuse("E_ARGS", "blend_pixels: blend op " + std::to_string(int(op)) + " does not exist");
    blend_unchecked(op, below, layer, weight);
    return {};
}

Status apply_channel_ops(std::span<f32> rgba, const std::array<ChannelOp, 4>& ops) {
    if (rgba.size() % 4 != 0) return refuse("E_ARGS", "apply_channel_ops: " + std::to_string(rgba.size()) + " floats is not whole RGBA texels");
    for (std::size_t i = 0; i < rgba.size(); i += 4)
        for (int c = 0; c < 4; ++c) {
            const f32 v = rgba[i + c] * ops[c].mul + ops[c].add;
            rgba[i + c] = ops[c].saturate ? clamp01(v) : v;
        }
    return {};
}

Status scale_normals(std::span<f32> rgba, f32 intensity) {
    if (rgba.size() % 4 != 0) return refuse("E_ARGS", "scale_normals: " + std::to_string(rgba.size()) + " floats is not whole RGBA texels");
    if (!std::isfinite(intensity)) return refuse("E_ARGS", "scale_normals: the intensity is not a finite number");
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        // z is rebuilt from x and y, so a BC5 map (no stored z) scales the same as a full one.
        const f32 x = rgba[i] * 2.f - 1.f, y = rgba[i + 1] * 2.f - 1.f;
        const f32 z = std::sqrt(std::max(0.f, 1.f - x * x - y * y));
        const f32 sx = x * intensity, sy = y * intensity;
        const f32 len = std::sqrt(sx * sx + sy * sy + z * z);
        const f32 nx = len > 1e-8f ? sx / len : 0.f, ny = len > 1e-8f ? sy / len : 0.f, nz = len > 1e-8f ? z / len : 1.f;
        rgba[i] = nx * .5f + .5f;
        rgba[i + 1] = ny * .5f + .5f;
        rgba[i + 2] = nz * .5f + .5f;
    }
    return {};
}

Status remap_cutoff(std::span<f32> rgba, f32 from_threshold, f32 to_threshold) {
    if (rgba.size() % 4 != 0) return refuse("E_ARGS", "remap_cutoff: " + std::to_string(rgba.size()) + " floats is not whole RGBA texels");
    if (!(from_threshold >= 0.f && from_threshold <= 1.f && to_threshold >= 0.f && to_threshold <= 1.f))
        return refuse("E_ARGS", "remap_cutoff: thresholds must lie in 0 to 1 (from " + number(from_threshold) + ", to " + number(to_threshold) + ")");
    for (std::size_t i = 3; i < rgba.size(); i += 4) {
        const f32 a = rgba[i];
        f32 out;
        if (a < from_threshold) {
            out = a <= 0.f ? 0.f : a / from_threshold * to_threshold;
            if (out >= to_threshold) out = std::nextafter(to_threshold, 0.f);   // rounding must not lift a cut texel over
        } else if (a >= 1.f) {
            out = 1.f;
        } else {
            out = from_threshold >= 1.f ? 1.f : to_threshold + (a - from_threshold) / (1.f - from_threshold) * (1.f - to_threshold);
        }
        rgba[i] = std::max(out, 0.f);
    }
    return {};
}

Status validate_recipe(const TextureRecipe& r) {
    Problems p;
    if (r.version == 0 || r.version > kRecipeVersion)
        p.args("version", std::to_string(r.version) + " is not a recipe version this EchoConstruct reads (1 to " + std::to_string(kRecipeVersion) + ")");
    if (u8(r.target) > u8(RecipeTarget::Mask)) p.args("target", "is not a recipe target");
    if ((r.width == 0) != (r.height == 0)) {
        p.args("width", "width and height are both 0 (sized from the sources) or both set");
    } else if (r.width != 0) {
        for (const auto& [name, side] : {std::pair<const char*, u32>{"width", r.width}, {"height", r.height}}) {
            if (side > kRecipeMaxSide) p.limit(name, "a recipe map is at most " + std::to_string(kRecipeMaxSide) + " px a side, not " + std::to_string(side));
            else if (!is_pot(side)) p.args(name, std::to_string(side) + " is not a power of two");
        }
    }
    if (r.layers.size() > kRecipeMaxLayers)
        p.limit("layers", "a recipe has at most " + std::to_string(kRecipeMaxLayers) + " layers, not " + std::to_string(r.layers.size()));
    for (std::size_t i = 0; i < r.layers.size(); ++i) {
        const RecipeLayer& l = r.layers[i];
        const std::string path = "layers[" + std::to_string(i) + "]";
        check_source(p, l.colour, path + ".colour");
        if (l.mask) check_source(p, *l.mask, path + ".mask");
        if (u8(l.blend) > u8(BlendOp::Lighten)) p.args(path + ".blend", "is not a blend op");
        check_range(p, path + ".opacity", l.opacity, 0.f, 1.f);
    }
    if (r.normal_base) check_source(p, *r.normal_base, "normal_base");
    check_range(p, "height_strength", r.height_strength, -64.f, 64.f);
    for (int c = 0; c < 4; ++c) {
        if (r.surface.channel[c]) check_source(p, *r.surface.channel[c], "surface.channels[" + std::to_string(c) + "]");
        check_range(p, "surface.constant[" + std::to_string(c) + "]", r.surface.constant[c], 0.f, 1.f);
    }
    return Status(std::move(p.found));
}

namespace {

void plan_source(SourcePlan& p, const RecipeSource& s, bool linear) {
    p = SourcePlan{};
    p.src = &s;
    p.linear = linear;
    p.adjust = s.brightness != 0.f || s.contrast != 0.f || s.saturation != 0.f || s.hue_deg != 0.f || s.gamma != 1.f || s.tint || s.invert;
    if (s.hue_deg != 0.f) {
        const f32 rad = s.hue_deg * 3.14159265358979f / 180.f;
        const f32 c = std::cos(rad), k = (1.f - c) / 3.f, r = std::sqrt(1.f / 3.f) * std::sin(rad);
        p.hue = {c + k, k - r, k + r, k + r, c + k, k - r, k - r, k + r, c + k};
    }
    if (s.kind == SourceKind::LinearGradient) {
        const f32 rad = s.angle_deg * 3.14159265358979f / 180.f;
        const f32 du = std::cos(rad), dv = -std::sin(rad), extent = std::abs(du) + std::abs(dv);
        p.grad_du = du / extent;
        p.grad_dv = dv / extent;
    }
    p.flat_a = s.a;
    p.flat_b = s.b;
    finish(p, true, p.flat_a.data());
    finish(p, true, p.flat_b.data());
}

struct Evaluation {
    const RecipeInputs&  inputs;
    RecipeScratch::Impl& s;
    Status&              notes;
    u32                  width{}, height{};

    // The source's texels, fetched once and cached at the size its repeat and turn need.
    Status bind(SourcePlan& p, const std::string& path) {
        const RecipeSource& src = *p.src;
        if (src.kind != SourceKind::Image && src.kind != SourceKind::StockMap) return {};
        const bool turned = (src.rotate90 & 1u) != 0;
        const u32  need_w = std::max(1u, turned ? ceil_div(height, src.repeat_v) : ceil_div(width, src.repeat_u));
        const u32  need_h = std::max(1u, turned ? ceil_div(width, src.repeat_u) : ceil_div(height, src.repeat_v));
        SourceKey key{src.kind, src.kind == SourceKind::Image ? src.image : std::string{}, src.kind == SourceKind::StockMap ? src.stock_texture : 0, need_w, need_h};
        if (auto it = s.cache.find(key); it != s.cache.end()) {
            it->second.used = s.clock;
            p.image = &it->second.image;
            if (it->second.stretched) stretched_note(path, it->second.image);
            return {};
        }
        RecipeImage got;
        if (!fetch(src, need_w, need_h, got)) return refuse("MAT.RECIPE.SOURCE_MISSING", source_missing(path, src));
        const bool stretched = u64(got.width) * need_h != u64(got.height) * need_w;
        if (got.width > need_w || got.height > need_h) got = box_down(got, std::min(got.width, need_w), std::min(got.height, need_h));
        p.image = s.insert(std::move(key), std::move(got), stretched);
        if (stretched) stretched_note(path, *p.image);
        return {};
    }

    bool fetch(const RecipeSource& src, u32 w, u32 h, RecipeImage& got) const {
        const bool called = src.kind == SourceKind::Image ? inputs.image && inputs.image(src.image, w, h, got)
                                                          : inputs.stock && inputs.stock(src.stock_texture, w, h, got);
        return called && got.width > 0 && got.height > 0 && got.rgba.size() == std::size_t(got.width) * got.height * 4;
    }

    void stretched_note(const std::string& path, const RecipeImage& img) {
        notes.add({Severity::Info, "MAT.RECIPE.STRETCHED",
                   path + ": the " + std::to_string(img.width) + "x" + std::to_string(img.height) + " image is stretched to the "
                       + std::to_string(width) + "x" + std::to_string(height) + " map's shape (no letterbox)",
                   "texture_recipe", {}});
    }

    // The size of an Image source as stored, asked for once per sha (a request of 0 x 0) and remembered.
    Status native_size(const RecipeSource& src, const std::string& path, std::array<u32, 2>& size) {
        if (auto it = s.native.find(src.image); it != s.native.end()) {
            size = it->second;
            return {};
        }
        RecipeImage got;
        if (!fetch(src, 0, 0, got)) return refuse("MAT.RECIPE.SOURCE_MISSING", source_missing(path, src));
        size = {got.width, got.height};
        s.native.emplace(src.image, size);
        s.insert(SourceKey{SourceKind::Image, src.image, 0, got.width, got.height}, std::move(got), false);
        return {};
    }
};

bool target_is_colour(RecipeTarget t) { return t == RecipeTarget::Colour || t == RecipeTarget::Glow; }

std::array<f32, 4> empty_texel(RecipeTarget t) {
    if (t == RecipeTarget::Glow) return {0.f, 0.f, 0.f, 1.f};
    return {1.f, 1.f, 1.f, 1.f};
}

template <class Body>
bool run_bands(u32 height, const std::atomic<bool>* cancel, u32 workers, const Body& body) {
    // With as many workers as 64-row bands, every band starts at once and a cancel would never be seen; rows are
    // independent, so smaller bands keep the output and let each worker poll the cancel several times per run.
    constexpr u32     kBandsPerWorker = 8;
    const u32         band_rows = std::clamp(ceil_div(height, workers * kBandsPerWorker), 1u, kBandRows);
    const u32         bands = ceil_div(height, band_rows);
    std::atomic<u32>  next{0};
    std::atomic<bool> stopped{false};
    run_on_workers(workers, [&](unsigned worker, unsigned) {
        while (!stopped.load(std::memory_order_relaxed)) {
            const u32 band = next.fetch_add(1);
            if (band >= bands) return;
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
                stopped = true;
                return;
            }
            body(worker, band * band_rows, std::min(height, (band + 1) * band_rows));
        }
    });
    return !stopped.load();
}

void composite_colour(const RecipeScratch::Impl& s, RecipeTarget target, u32 width, u32 height, u32 y0, u32 y1, f32* below, BandBuffers& b) {
    const std::size_t n = std::size_t(y1 - y0) * width;
    if (s.layers.empty()) {
        const std::array<f32, 4> fill = empty_texel(target);
        for (std::size_t i = 0; i < n; ++i) std::copy(fill.begin(), fill.end(), below + i * 4);
        return;
    }
    std::fill(below, below + n * 4, 0.f);
    const bool display_mutant = detail::g_recipe_mutant == RecipeMutant::BlendInDisplaySpace;
    for (const LayerPlan& lp : s.layers) {
        f32* layer = b.layer.data();
        f32* mask = b.mask.data();
        f32* weight = b.weight.data();
        eval_source(lp.colour, width, height, y0, y1, layer);
        if (lp.masked) eval_source(lp.mask, width, height, y0, y1, mask);
        for (std::size_t i = 0; i < n; ++i) {
            const f32 m = lp.masked ? clamp01(luminance(mask + i * 4) * mask[i * 4 + 3]) : 1.f;
            const f32 w = clamp01(m * lp.opacity * clamp01(layer[i * 4 + 3]));
            const f32 under = below[i * 4 + 3];
            const f32 coverage = under + (1.f - under) * w;   // straight alpha "over"
            weight[i] = coverage > 0.f ? w / coverage : 0.f;
            mask[i * 4] = coverage;
        }
        if (display_mutant)
            for (std::size_t i = 0; i < n; ++i) rgb_to_display(below + i * 4), rgb_to_display(layer + i * 4);
        blend_unchecked(lp.blend, {below, n * 4}, {layer, n * 4}, {weight, n});
        for (std::size_t i = 0; i < n; ++i) {
            if (display_mutant) rgb_to_linear(below + i * 4);
            below[i * 4 + 3] = mask[i * 4];
        }
    }
}

// Opacity, Mask and the Normal target's heights: one value per texel (luminance x alpha), kept in r = g = b.
void composite_single(const RecipeScratch::Impl& s, RecipeTarget target, u32 width, u32 height, u32 y0, u32 y1, f32* below, BandBuffers& b) {
    const std::size_t n = std::size_t(y1 - y0) * width;
    const f32 start = s.layers.empty() && target != RecipeTarget::Normal ? 1.f : 0.f;
    for (std::size_t i = 0; i < n; ++i) below[i * 4] = below[i * 4 + 1] = below[i * 4 + 2] = start, below[i * 4 + 3] = 1.f;
    for (const LayerPlan& lp : s.layers) {
        f32* layer = b.layer.data();
        f32* mask = b.mask.data();
        f32* weight = b.weight.data();
        eval_source(lp.colour, width, height, y0, y1, layer);
        if (lp.masked) eval_source(lp.mask, width, height, y0, y1, mask);
        for (std::size_t i = 0; i < n; ++i) {
            f32* t = layer + i * 4;
            const f32 v = clamp01(luminance(t) * t[3]);
            t[0] = t[1] = t[2] = v, t[3] = 1.f;
            weight[i] = clamp01((lp.masked ? luminance(mask + i * 4) * mask[i * 4 + 3] : 1.f) * lp.opacity);
        }
        blend_unchecked(lp.blend, {below, n * 4}, {layer, n * 4}, {weight, n});
        for (std::size_t i = 0; i < n; ++i) below[i * 4 + 3] = 1.f;
    }
    for (std::size_t i = 0; i < n * 4; ++i) below[i] = clamp01(below[i]);
}

void composite_surface(const RecipeScratch::Impl& s, const TextureRecipe& r, u32 width, u32 height, u32 y0, u32 y1, f32* below, BandBuffers& b) {
    const std::size_t n = std::size_t(y1 - y0) * width;
    f32* layer = b.layer.data();
    f32* mask = b.mask.data();
    f32* weight = b.weight.data();
    for (int c = 0; c < 4; ++c) {
        if (!s.surface_set[c]) {
            for (std::size_t i = 0; i < n; ++i) below[i * 4 + c] = r.surface.constant[c];
            continue;
        }
        eval_source(s.surface[c], width, height, y0, y1, mask);
        for (std::size_t i = 0; i < n; ++i) below[i * 4 + c] = clamp01(luminance(mask + i * 4) * mask[i * 4 + 3]);
    }
    for (const LayerPlan& lp : s.layers) {
        eval_source(lp.colour, width, height, y0, y1, layer);
        if (lp.masked) eval_source(lp.mask, width, height, y0, y1, mask);
        for (std::size_t i = 0; i < n; ++i) weight[i] = clamp01((lp.masked ? luminance(mask + i * 4) * mask[i * 4 + 3] : 1.f) * lp.opacity);
        blend_unchecked(lp.blend, {below, n * 4}, {layer, n * 4}, {weight, n});
    }
    for (std::size_t i = 0; i < n * 4; ++i) below[i] = clamp01(below[i]);
}

// Normal = normalize(-dh/du * k, -dh/dv * k, 1) by a 3x3 Sobel with wrap addressing; then UDN onto normal_base.
void heights_to_normals(const RecipeScratch::Impl& s, const TextureRecipe& r, u32 width, u32 height, u32 y0, u32 y1, f32* out, BandBuffers& b) {
    const f32* h = s.heights.data();
    const f32  kx = f32(width) * kHeightRelief * r.height_strength / 8.f, ky = f32(height) * kHeightRelief * r.height_strength / 8.f;
    const bool flip_y = detail::g_recipe_mutant == RecipeMutant::SobelYFlipped;
    if (s.has_normal_base) eval_source(s.normal_base, width, height, y0, y1, b.layer.data());
    const auto at = [&](u32 x, u32 y) { return h[std::size_t(y) * width + x]; };
    for (u32 y = y0; y < y1; ++y) {
        const u32 ym = (y + height - 1) % height, yp = (y + 1) % height;
        for (u32 x = 0; x < width; ++x) {
            const u32 xm = (x + width - 1) % width, xp = (x + 1) % width;
            const f32 du = (at(xp, ym) + 2.f * at(xp, y) + at(xp, yp)) - (at(xm, ym) + 2.f * at(xm, y) + at(xm, yp));
            f32       dv = (at(xm, yp) + 2.f * at(x, yp) + at(xp, yp)) - (at(xm, ym) + 2.f * at(x, ym) + at(xp, ym));
            if (flip_y) dv = -dv;
            f32 nx = -du * kx, ny = -dv * ky, nz = 1.f;
            f32 len = std::sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len, ny /= len, nz /= len;
            const std::size_t i = std::size_t(y - y0) * width + x;
            if (s.has_normal_base) {
                const f32* base = b.layer.data() + i * 4;
                nx += base[0] * 2.f - 1.f;
                ny += base[1] * 2.f - 1.f;
                nz = base[2] * 2.f - 1.f;
                len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-8f) nx /= len, ny /= len, nz /= len;
                else nx = 0.f, ny = 0.f, nz = 1.f;
            }
            f32* t = out + (std::size_t(y) * width + x) * 4;
            t[0] = nx * .5f + .5f, t[1] = ny * .5f + .5f, t[2] = nz * .5f + .5f, t[3] = 1.f;
        }
    }
}

}  // namespace

Status evaluate_recipe(const TextureRecipe& recipe, const RecipeInputs& inputs, u32 default_side, u32 max_side, RecipeScratch& scratch,
                       RecipeImage& out, const std::atomic<bool>* cancel) {
    if (Status valid = validate_recipe(recipe); !valid.ok()) return valid;
    RecipeScratch::Impl& s = scratch.impl();
    ++s.clock;
    Status     notes;
    Evaluation e{inputs, s, notes};

    // Size: the recipe's own, else the largest Image source, else the caller's default; POT, then halved to max_side.
    u32 width = recipe.width, height = recipe.height;
    if (width == 0) {
        u64 largest = 0;
        for (std::size_t i = 0; i < recipe.layers.size(); ++i) {
            const RecipeLayer& l = recipe.layers[i];
            if (!l.visible) continue;
            const std::string path = "layers[" + std::to_string(i) + "]";
            for (const auto& [src, part] : {std::pair<const RecipeSource*, const char*>{&l.colour, ".colour"}, {l.mask ? &*l.mask : nullptr, ".mask"}}) {
                if (src == nullptr || src->kind != SourceKind::Image) continue;
                std::array<u32, 2> size{};
                if (Status found = e.native_size(*src, path + part, size); !found.ok()) return found;
                if (u64(size[0]) * size[1] > largest) largest = u64(size[0]) * size[1], width = size[0], height = size[1];
            }
        }
        if (largest == 0) width = height = default_side == 0 ? kDefaultSide : default_side;
        width = pot_at_least(width);
        height = pot_at_least(height);
    }
    const u32 cap = max_side == 0 ? kRecipeMaxSide : std::min(max_side, kRecipeMaxSide);
    while (std::max(width, height) > cap && std::max(width, height) > kMinSide) width = std::max(kMinSide, width / 2), height = std::max(kMinSide, height / 2);
    width = std::max(width, kMinSide);
    height = std::max(height, kMinSide);
    e.width = width;
    e.height = height;

    const bool colour = target_is_colour(recipe.target);
    s.layers.clear();
    for (std::size_t i = 0; i < recipe.layers.size(); ++i) {
        const RecipeLayer& l = recipe.layers[i];
        if (!l.visible) continue;
        const std::string path = "layers[" + std::to_string(i) + "]";
        LayerPlan& lp = s.layers.emplace_back();
        plan_source(lp.colour, l.colour, colour);
        if (Status bound = e.bind(lp.colour, path + ".colour"); !bound.ok()) return bound;
        lp.masked = l.mask.has_value();
        if (lp.masked) {
            plan_source(lp.mask, *l.mask, false);
            if (Status bound = e.bind(lp.mask, path + ".mask"); !bound.ok()) return bound;
        }
        lp.blend = l.blend;
        lp.opacity = l.opacity;
    }
    s.surface_set = {};
    if (recipe.target == RecipeTarget::Surface)
        for (int c = 0; c < 4; ++c) {
            if (!recipe.surface.channel[c]) continue;
            s.surface_set[c] = true;
            plan_source(s.surface[c], *recipe.surface.channel[c], false);
            if (Status bound = e.bind(s.surface[c], "surface.channels[" + std::to_string(c) + "]"); !bound.ok()) return bound;
        }
    s.has_normal_base = recipe.target == RecipeTarget::Normal && recipe.normal_base.has_value();
    if (s.has_normal_base) {
        plan_source(s.normal_base, *recipe.normal_base, false);
        s.normal_base.adjust = false;   // a normal map's texels are directions, not colours
        if (Status bound = e.bind(s.normal_base, "normal_base"); !bound.ok()) return bound;
    }

    const u32 workers = std::max(1u, std::min(codecs::encode_threads(), ceil_div(height, kBandRows)));
    if (s.bands.size() < workers) s.bands.resize(workers);
    for (BandBuffers& b : s.bands) {
        b.layer.resize(std::size_t(width) * kBandRows * 4);
        b.mask.resize(std::size_t(width) * kBandRows * 4);
        b.weight.resize(std::size_t(width) * kBandRows);
    }
    out.width = width;
    out.height = height;
    out.rgba.resize(std::size_t(width) * height * 4);
    f32* pixels = out.rgba.data();
    const bool normal = recipe.target == RecipeTarget::Normal;
    if (normal) s.heights.resize(std::size_t(width) * height);

    const bool done = run_bands(height, cancel, workers, [&](unsigned worker, u32 y0, u32 y1) {
        f32* below = pixels + std::size_t(y0) * width * 4;
        BandBuffers& b = s.bands[worker];
        switch (recipe.target) {
            case RecipeTarget::Colour:
            case RecipeTarget::Glow: composite_colour(s, recipe.target, width, height, y0, y1, below, b); break;
            case RecipeTarget::Surface: composite_surface(s, recipe, width, height, y0, y1, below, b); break;
            case RecipeTarget::Normal:
            case RecipeTarget::Opacity:
            case RecipeTarget::Mask: composite_single(s, recipe.target, width, height, y0, y1, below, b); break;
        }
        if (normal)
            for (std::size_t i = 0, n = std::size_t(y1 - y0) * width; i < n; ++i) s.heights[std::size_t(y0) * width + i] = below[i * 4];
    });
    if (!done) return refuse("E_CANCELLED", "the texture recipe evaluation was cancelled");
    if (normal) {
        const bool shaded = run_bands(height, cancel, workers, [&](unsigned worker, u32 y0, u32 y1) {
            heights_to_normals(s, recipe, width, height, y0, y1, pixels, s.bands[worker]);
        });
        if (!shaded) return refuse("E_CANCELLED", "the texture recipe evaluation was cancelled");
    }
    return notes;
}

namespace {
template <class F>
void each_source(const TextureRecipe& r, F f) {
    for (const RecipeLayer& l : r.layers) {
        f(l.colour);
        if (l.mask) f(*l.mask);
    }
    if (r.normal_base) f(*r.normal_base);
    for (const std::optional<RecipeSource>& c : r.surface.channel)
        if (c) f(*c);
}
}  // namespace

std::vector<std::string> recipe_images(const TextureRecipe& r) {
    std::vector<std::string> out;
    each_source(r, [&](const RecipeSource& s) {
        if (s.kind == SourceKind::Image) out.push_back(s.image);
    });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<u64> recipe_stock_textures(const TextureRecipe& r) {
    std::vector<u64> out;
    each_source(r, [&](const RecipeSource& s) {
        if (s.kind == SourceKind::StockMap) out.push_back(s.stock_texture);
    });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace echo::importers
