#include <ui/material_composite.hpp>
#include <ui/project_assets.hpp>

#include "material_file_internal.hpp"
#include "material_sidecar.hpp"

#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/blob_ref.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;
using importers::RecipeImage;

std::atomic<u64> g_composite_runs{0};

Diagnostic info(std::string code, std::string message) { return {Severity::Info, std::move(code), std::move(message), {}, {}}; }
Status refused(std::string code, std::string message) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return s;
}
template <class T>
Result<T> refused_result(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::optional<u64> parse_hex(std::string_view s) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}
// A bound map's texture key: a Document texture's name or a game map's key; the shader's own has none.
std::optional<u64> bound_key(const std::optional<SocketId>& bound) { return bound ? std::optional<u64>(bound->value) : std::nullopt; }
bool is_document_map(const std::optional<SocketId>& bound) { return bound && bound->kind == SocketKeyKind::Tex; }

f32 clamp01(f32 v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }
f32 to_linear(f32 c) { return c <= .04045f ? c / 12.92f : std::pow((c + .055f) / 1.055f, 2.4f); }
f32 to_display(f32 c) {
    c = clamp01(c);
    return c <= .0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - .055f;
}
f32 luminance(const f32* t) { return .2126f * t[0] + .7152f * t[1] + .0722f * t[2]; }
f32 smoothstep(f32 lo, f32 hi, f32 x) {
    const f32 t = clamp01((x - lo) / std::max(hi - lo, 1e-6f));
    return t * t * (3.f - 2.f * t);
}

codecs::InputRole role_of(MapTarget t) {
    switch (t) {
        case MapTarget::Colour: return codecs::InputRole::Albedo;
        case MapTarget::Glow: return codecs::InputRole::Emissive;
        case MapTarget::Metal:
        case MapTarget::Roughness: return codecs::InputRole::Surface;
        case MapTarget::Opacity: return codecs::InputRole::Opacity;
    }
    return codecs::InputRole::Unknown;
}
const char* target_text(MapTarget t) {
    switch (t) {
        case MapTarget::Colour: return "colour";
        case MapTarget::Glow: return "glow";
        case MapTarget::Metal: return "metal";
        case MapTarget::Roughness: return "roughness";
        case MapTarget::Opacity: return "opacity";
    }
    return "colour";
}
bool is_colour(codecs::InputRole r) { return r == codecs::InputRole::Albedo || r == codecs::InputRole::Emissive; }

std::optional<Symbol64> socket_input(const Socket& s) {
    const std::optional<u64> v = key_value(s.id, SocketKeyKind::Tex);
    return v ? std::optional<Symbol64>(Symbol64{*v}) : std::nullopt;
}
const Socket* slot_socket(const MaterialGraph& g, codecs::InputRole role) {
    for (const Socket& s : g.sockets)
        if (s.kind == SocketKind::Texture && s.enabled && s.role == role && socket_input(s)) return &s;
    return nullptr;
}

std::array<f32, 4> neutral_texel(codecs::InputRole role) {
    if (role == codecs::InputRole::Emissive) return {0.f, 0.f, 0.f, 1.f};
    if (role == codecs::InputRole::Surface) return {0.f, 1.f, 0.f, 1.f};   // SurfaceChannels' constant: no metal, rough
    return {1.f, 1.f, 1.f, 1.f};
}

// Bilinear with wrap addressing (tiling maps stay seamless); an equal size copies the texels exactly.
void resample(const RecipeImage& in, Size size, std::vector<f32>& out) {
    const std::size_t n = std::size_t(size.width) * size.height;
    out.resize(n * 4);
    if (in.width == size.width && in.height == size.height) {
        std::copy(in.rgba.begin(), in.rgba.begin() + static_cast<std::ptrdiff_t>(n * 4), out.begin());
        return;
    }
    const auto wrap = [](i64 i, u32 m) { return static_cast<std::size_t>(((i % i64(m)) + i64(m)) % i64(m)); };
    const f32 sx = f32(in.width) / f32(size.width), sy = f32(in.height) / f32(size.height);
    for (u32 y = 0; y < size.height; ++y) {
        const f32 v = (f32(y) + .5f) * sy - .5f;
        const i64 y0 = static_cast<i64>(std::floor(v));
        const f32 fy = v - f32(y0);
        const std::size_t r0 = wrap(y0, in.height) * in.width, r1 = wrap(y0 + 1, in.height) * in.width;
        for (u32 x = 0; x < size.width; ++x) {
            const f32 u = (f32(x) + .5f) * sx - .5f;
            const i64 x0 = static_cast<i64>(std::floor(u));
            const f32 fx = u - f32(x0);
            const std::size_t c0 = wrap(x0, in.width), c1 = wrap(x0 + 1, in.width);
            const f32* a = &in.rgba[(r0 + c0) * 4];
            const f32* b = &in.rgba[(r0 + c1) * 4];
            const f32* c = &in.rgba[(r1 + c0) * 4];
            const f32* d = &in.rgba[(r1 + c1) * 4];
            f32* o = &out[(std::size_t(y) * size.width + x) * 4];
            for (int k = 0; k < 4; ++k) o[k] = (a[k] * (1.f - fx) + b[k] * fx) * (1.f - fy) + (c[k] * (1.f - fx) + d[k] * fx) * fy;
        }
    }
}

bool fetch(const CompositeInputs& in, u64 key, Size size, std::vector<f32>& out) {
    RecipeImage raw;
    if (!in.maps.stock || !in.maps.stock(key, size.width, size.height, raw)) return false;
    if (raw.width == 0 || raw.height == 0 || raw.rgba.size() < std::size_t(raw.width) * raw.height * 4) return false;
    resample(raw, size, out);
    return true;
}

// Noise and gradients come from the recipe engine, so there is one implementation of each generator.
bool generate(const importers::RecipeSource& src, bool colour, Size size, importers::RecipeScratch& scratch, std::vector<f32>& out,
              const std::atomic<bool>* cancel) {
    importers::TextureRecipe recipe;
    recipe.target = colour ? importers::RecipeTarget::Colour : importers::RecipeTarget::Mask;
    recipe.width = size.width;
    recipe.height = size.height;
    importers::RecipeLayer layer;
    layer.colour = src;
    recipe.layers.push_back(std::move(layer));
    RecipeImage image;
    if (!importers::evaluate_recipe(recipe, {}, size.width, std::max(size.width, size.height), scratch, image, cancel).ok()) return false;
    if (image.width != size.width || image.height != size.height) return false;
    out = std::move(image.rgba);
    return true;
}

importers::RecipeSource noise_source(const Source& s, u32 seed, f32 scale) {
    importers::RecipeSource r;
    r.kind = importers::SourceKind::Noise;
    r.a = s.colour;
    r.b = s.colour_b;
    r.scale = std::clamp(scale, .5f, 512.f);
    r.seed = seed;
    return r;
}

// Bump edges: |divergence| of the normal map's xy, scaled so the preview and the full size agree.
void edge_strength(const std::vector<f32>& normals, Size size, std::vector<f32>& out) {
    const std::size_t n = std::size_t(size.width) * size.height;
    out.assign(n, 0.f);
    const f32 per_texel = f32(std::max(size.width, size.height)) / 256.f;
    for (u32 y = 0; y < size.height; ++y) {
        const u32 up = (y + size.height - 1) % size.height, down = (y + 1) % size.height;
        for (u32 x = 0; x < size.width; ++x) {
            const u32 left = (x + size.width - 1) % size.width, right = (x + 1) % size.width;
            const auto nx = [&](u32 xx, u32 yy) { return normals[(std::size_t(yy) * size.width + xx) * 4] * 2.f - 1.f; };
            const auto ny = [&](u32 xx, u32 yy) { return normals[(std::size_t(yy) * size.width + xx) * 4 + 1] * 2.f - 1.f; };
            const f32 k = .5f * (nx(right, y) - nx(left, y)) + .5f * (ny(x, down) - ny(x, up));
            out[std::size_t(y) * size.width + x] = clamp01(std::fabs(k) * per_texel * 2.f);
        }
    }
}

struct SlotWork {
    const Socket*      socket{};
    Symbol64           input{};
    codecs::InputRole  role{};
    std::vector<f32>   original, work;
    std::vector<u8>    touched;
};

struct Compositor {
    const MaterialGraph&        g;
    const CompositeInputs&      in;
    Size                        size;
    std::size_t                 n;
    const std::atomic<bool>*    cancel;
    CompositeResult&            out;
    importers::RecipeScratch    scratch;
    std::vector<SlotWork>       slots;
    std::vector<f32>            layer, weight, below, mask, noise;
    std::optional<std::vector<f32>> edges;   // computed on the first edge-wear layer

    bool cancelled() const { return cancel != nullptr && cancel->load(std::memory_order_relaxed); }

    SlotWork& slot(const Socket& s) {
        for (SlotWork& w : slots)
            if (w.socket == &s) return w;
        SlotWork& w = slots.emplace_back();
        w.socket = &s;
        w.input = *socket_input(s);
        w.role = s.role;
        const std::optional<u64> key = bound_key(s.bound);
        if (!key || !fetch(in, *key, size, w.original)) {
            if (key) out.notes.push_back(info("MAT.LAYERS.BASE_MISSING", s.label + " could not be read, so the layers paint over a plain map."));
            const std::array<f32, 4> fill = neutral_texel(s.role);
            w.original.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i) std::copy(fill.begin(), fill.end(), w.original.begin() + static_cast<std::ptrdiff_t>(i * 4));
        }
        w.work = w.original;
        if (is_colour(w.role))
            for (std::size_t i = 0; i < n; ++i)
                for (int k = 0; k < 3; ++k) w.work[i * 4 + k] = to_linear(w.work[i * 4 + k]);
        w.touched.assign(n, 0);
        return w;
    }

    // The layer's colour (linear on colour maps) or value (luminance, in r = g = b), with its coverage in alpha.
    bool source(const PaintLayer& l, bool colour) {
        const Source& s = l.src;
        layer.resize(n * 4);
        const auto fill = [&](const std::array<f32, 4>& c, const f32* alpha) {
            std::array<f32, 4> t = c;
            if (colour) for (int k = 0; k < 3; ++k) t[k] = to_linear(t[k]);
            else t[0] = t[1] = t[2] = luminance(c.data());
            for (std::size_t i = 0; i < n; ++i) {
                std::copy(t.begin(), t.end(), layer.begin() + static_cast<std::ptrdiff_t>(i * 4));
                if (alpha != nullptr) layer[i * 4 + 3] = c[3] * alpha[i];
            }
        };
        switch (s.kind) {
            case LayerSourceKind::Colour: fill(s.colour, nullptr); return true;
            case LayerSourceKind::Texture:
            case LayerSourceKind::TextureChannel: {
                if (!fetch(in, s.texture, size, layer)) return false;
                for (std::size_t i = 0; i < n; ++i) {
                    f32* t = &layer[i * 4];
                    if (s.kind == LayerSourceKind::TextureChannel) {
                        t[0] = t[1] = t[2] = t[std::min<u8>(s.channel, 3)];
                        t[3] = 1.f;
                    }
                    if (colour) for (int k = 0; k < 3; ++k) t[k] = to_linear(t[k]);
                    else t[0] = t[1] = t[2] = luminance(t);
                }
                return true;
            }
            case LayerSourceKind::Noise: return generate(noise_source(s, s.seed, s.scale), colour, size, scratch, layer, cancel);
            case LayerSourceKind::Gradient: {
                importers::RecipeSource r;
                r.kind = s.radial ? importers::SourceKind::RadialGradient : importers::SourceKind::LinearGradient;
                r.a = s.colour;
                r.b = s.colour_b;
                r.angle_deg = s.angle_deg;
                return generate(r, colour, size, scratch, layer, cancel);
            }
            case LayerSourceKind::EdgeWear: {
                if (!edges) {
                    edges.emplace();
                    const Socket* bump = slot_socket(g, codecs::InputRole::Normal);
                    const std::optional<u64> key = bump != nullptr ? bound_key(bump->bound) : std::nullopt;
                    std::vector<f32> normals;
                    if (key && fetch(in, *key, size, normals)) edge_strength(normals, size, *edges);
                    else edges->assign(n, 0.f);
                    if (!key) out.notes.push_back(info("MAT.LAYERS.EDGE_NO_BUMP", "Edge wear follows the bump map, and this material has none, so "
                                                                                "its edge-wear layers paint nothing. Add a bump map, or use Noise."));
                }
                importers::RecipeSource grey = noise_source(s, s.seed, s.scale);
                grey.a = {1.f, 1.f, 1.f, 1.f};
                grey.b = {0.f, 0.f, 0.f, 1.f};
                if (!generate(grey, false, size, scratch, noise, cancel)) return false;
                weight.resize(n);
                const f32 from = 1.f - clamp01(s.amount);
                for (std::size_t i = 0; i < n; ++i)
                    weight[i] = s.amount <= 0.f ? 0.f : smoothstep(from, std::min(1.f, from + .3f), (*edges)[i] * (.6f + .8f * noise[i * 4]));
                fill(s.colour, weight.data());
                return true;
            }
        }
        return false;
    }

    bool mask_of(const PaintLayer& l) {
        mask.clear();
        if (!l.mask || g_composite_mutant == CompositeMutant::IgnoreMask) return true;
        const auto it = std::ranges::find(in.masks, *l.mask, &std::pair<ResourceId, u64>::first);
        if (it == in.masks.end() || !fetch(in, it->second, size, mask)) return false;
        for (std::size_t i = 0; i < n; ++i) mask[i] = clamp01(luminance(&mask[i * 4]) * mask[i * 4 + 3]);
        mask.resize(n);
        return true;
    }

    void paint(const PaintLayer& l) {
        const Socket* s = slot_socket(g, role_of(l.target));
        if (s == nullptr) {
            out.notes.push_back(info("MAT.LAYERS.NO_SLOT", "\"" + l.name + "\": this material has no " + target_text(l.target) +
                                                                " map, so the layer paints nothing."));
            return;
        }
        SlotWork& w = slot(*s);
        const bool colour = is_colour(w.role);
        if (!mask_of(l)) {
            out.notes.push_back(info("MAT.LAYERS.SOURCE_MISSING", "\"" + l.name + "\": its mask could not be read, so the layer paints nothing."));
            return;
        }
        if (!source(l, colour)) {
            if (!cancelled()) out.notes.push_back(info("MAT.LAYERS.SOURCE_MISSING", "\"" + l.name + "\": its map could not be read, so the layer paints nothing."));
            return;
        }
        weight.resize(n);
        const f32 opacity = clamp01(l.opacity);
        for (std::size_t i = 0; i < n; ++i) {
            weight[i] = clamp01((mask.empty() ? 1.f : mask[i]) * opacity * clamp01(layer[i * 4 + 3]));
            if (weight[i] > 0.f) w.touched[i] = 1;
        }
        const int channel = l.target == MapTarget::Metal ? 0 : (l.target == MapTarget::Roughness ? 1 : -1);
        if (channel >= 0) {
            below.resize(n * 4);
            for (std::size_t i = 0; i < n; ++i) {
                below[i * 4] = below[i * 4 + 1] = below[i * 4 + 2] = w.work[i * 4 + channel];
                below[i * 4 + 3] = layer[i * 4 + 3] = 1.f;
            }
            if (!importers::blend_pixels(l.blend, below, layer, weight).ok()) return;
            for (std::size_t i = 0; i < n; ++i) w.work[i * 4 + channel] = clamp01(below[i * 4]);
            return;
        }
        if (colour) {
            for (std::size_t i = 0; i < n; ++i) layer[i * 4 + 3] = w.work[i * 4 + 3];   // a layer never changes the map's alpha
        } else {
            for (std::size_t i = 0; i < n; ++i) layer[i * 4 + 3] = layer[i * 4];         // opacity maps: the value in every channel
        }
        if (!importers::blend_pixels(l.blend, w.work, layer, weight).ok()) return;
        if (colour)
            for (std::size_t i = 0; i < n; ++i) w.work[i * 4 + 3] = layer[i * 4 + 3];
        else
            for (f32& v : w.work) v = clamp01(v);
    }

    void finish() {
        for (SlotWork& w : slots) {
            CompositeMap& m = out.maps.emplace_back();
            m.input = w.input;
            m.role = w.role;
            m.image.width = size.width;
            m.image.height = size.height;
            m.image.rgba = std::move(w.original);
            const bool colour = is_colour(w.role);
            for (std::size_t i = 0; i < n; ++i) {
                if (w.touched[i] == 0) continue;
                f32* o = &m.image.rgba[i * 4];
                const f32* v = &w.work[i * 4];
                for (int k = 0; k < 4; ++k) o[k] = colour && k < 3 ? to_display(v[k]) : v[k];
            }
        }
    }
};

}  // namespace

u64 composite_runs() noexcept { return g_composite_runs.load(std::memory_order_relaxed); }

std::optional<MapTarget> map_target_of(codecs::InputRole role, std::size_t channel) {
    switch (role) {
        case codecs::InputRole::Albedo: return MapTarget::Colour;
        case codecs::InputRole::Emissive: return MapTarget::Glow;
        case codecs::InputRole::Opacity: return MapTarget::Opacity;
        case codecs::InputRole::Surface: return channel == 1 ? MapTarget::Roughness : MapTarget::Metal;
        default: return std::nullopt;
    }
}

CompositeResult composite(const MaterialGraph& g, std::span<const PaintLayer> layers, Size size, const CompositeInputs& in,
                          const std::atomic<bool>* cancel) {
    g_composite_runs.fetch_add(1, std::memory_order_relaxed);
    CompositeResult out;
    if (layers.empty() || size.width == 0 || size.height == 0) return out;
    Compositor c{g, in, size, std::size_t(size.width) * size.height, cancel, out, {}, {}, {}, {}, {}, {}, {}, {}};
    for (const PaintLayer& l : layers) {
        if (c.cancelled()) {
            out.maps.clear();
            out.cancelled = true;
            return out;
        }
        c.paint(l);
    }
    if (c.cancelled()) {
        out.cancelled = true;
        return out;
    }
    c.finish();
    return out;
}

// ── The stack as sidecar text: layers split by ';', fields by ','; names percent-escaped. Masks by texture name.
namespace {

// The sidecar's escapes: the format's eight separator bytes and their fixed %XX codes.
std::string_view percent_code(char ch) {
    switch (ch) {
    case '%': return "%25";
    case ',': return "%2C";
    case ';': return "%3B";
    case '|': return "%7C";
    case '=': return "%3D";
    case '\t': return "%09";
    case '\n': return "%0A";
    default: return "%0D";
    }
}

std::string escape(std::string_view s) {
    std::string out;
    for (const char ch : s) {
        if (ch == '%' || ch == ',' || ch == ';' || ch == '|' || ch == '=' || ch == '\t' || ch == '\n' || ch == '\r') {
            out += percent_code(ch);
        } else {
            out += ch;
        }
    }
    return out;
}
std::string unescape(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        unsigned v = 0;
        if (s[i] == '%' && i + 2 < s.size() && std::from_chars(s.data() + i + 1, s.data() + i + 3, v, 16).ec == std::errc{}) {
            out += static_cast<char>(v);
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}
void put(std::string& out, f32 v) {
    char text[32];
    const auto [end, ec] = std::to_chars(text, text + sizeof text, v);
    out.append(text, ec == std::errc{} ? end : text);
    out += ',';
}
void put(std::string& out, u64 v) {
    out += std::to_string(v);
    out += ',';
}
std::vector<std::string_view> split(std::string_view text, char sep) {
    std::vector<std::string_view> parts;
    while (!text.empty()) {
        const std::size_t at = text.find(sep);
        parts.push_back(text.substr(0, at));
        if (at == std::string_view::npos) break;
        text.remove_prefix(at + 1);
    }
    return parts;
}
template <class T>
bool get(std::string_view s, T& v) {
    return std::from_chars(s.data(), s.data() + s.size(), v).ec == std::errc{};
}

const model::Resource* texture_named(const model::Document& doc, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

}  // namespace

std::string paint_layers_to_text(const EditorController& c, std::span<const PaintLayer> layers) {
    std::string out;
    for (const PaintLayer& l : layers) {
        if (!out.empty()) out += ';';
        out += escape(l.name);
        out += ',';
        put(out, u64(l.src.kind));
        put(out, u64(l.target));
        put(out, u64(l.blend));
        put(out, l.opacity);
        const model::Resource* mask = l.mask ? model::find_resource(c.document(), *l.mask) : nullptr;
        put(out, mask != nullptr ? static_cast<u64>(mask->name) : u64{0});
        for (const f32 v : l.src.colour) put(out, v);
        for (const f32 v : l.src.colour_b) put(out, v);
        put(out, l.src.texture);
        put(out, u64(l.src.channel));
        put(out, l.src.scale);
        put(out, u64(l.src.seed));
        put(out, l.src.amount);
        put(out, l.src.angle_deg);
        out += l.src.radial ? '1' : '0';
    }
    return out;
}

std::vector<PaintLayer> paint_layers_from_text(const EditorController& c, std::string_view text) {
    std::vector<PaintLayer> layers;
    for (const std::string_view part : split(text, ';')) {
        const std::vector<std::string_view> f = split(part, ',');
        if (f.size() != 21) return {};
        PaintLayer l;
        u64 kind = 0, target = 0, blend = 0, mask = 0, channel = 0, seed = 0;
        bool ok = get(f[1], kind) && get(f[2], target) && get(f[3], blend) && get(f[4], l.opacity) && get(f[5], mask);
        for (int k = 0; k < 4; ++k) ok = ok && get(f[6 + k], l.src.colour[k]) && get(f[10 + k], l.src.colour_b[k]);
        ok = ok && get(f[14], l.src.texture) && get(f[15], channel) && get(f[16], l.src.scale) && get(f[17], seed) && get(f[18], l.src.amount) &&
             get(f[19], l.src.angle_deg);
        if (!ok || kind > u64(LayerSourceKind::Gradient) || target >= kMapTargets || blend > u64(BlendMode::Lighten) || channel > 3) return {};
        l.name = unescape(f[0]);
        l.src.kind = static_cast<LayerSourceKind>(kind);
        l.target = static_cast<MapTarget>(target);
        l.blend = static_cast<BlendMode>(blend);
        l.src.channel = static_cast<u8>(channel);
        l.src.seed = static_cast<u32>(seed);
        l.src.radial = f[20] == "1";
        if (mask != 0)
            if (const model::Resource* r = texture_named(c.document(), mask)) l.mask = r->id;
        layers.push_back(std::move(l));
    }
    return layers;
}

// ── The controller side: records, plans, installs.
namespace {

mated::LayerRecord* current_record(const EditorController& c, const model::Resource& material) {
    std::vector<mated::LayerRecord>& records = mated::sidecar(c).layers;
    const u64 name = static_cast<u64>(material.name);
    const codecs::MaterialRef ref{name, material.id};
    for (auto r = records.rbegin(); r != records.rend(); ++r) {
        if (r->material != name || r->made.empty()) continue;
        const bool live = std::ranges::all_of(r->made, [&](const std::pair<u64, u64>& made) {
            const model::Resource* bound = mated::slot_texture(c, ref, Symbol64{made.first});
            return bound != nullptr && mated::cached_body_hash(c, *bound) == made.second;
        });
        if (live) return &*r;
    }
    return nullptr;
}

std::shared_ptr<const model::TextureBody> stored_body(const EditorController& c, const std::string& sha) {
    if (sha.empty()) return nullptr;
    const fs::path file = recipe_source_path(c, sha);
    if (file.empty()) return nullptr;
    std::ifstream in(file, std::ios::binary);
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Result<model::TextureBody> body = ecmat_detail::ectex_body(bytes, echo::path_utf8(file));
    return body.has_value() ? std::make_shared<const model::TextureBody>(std::move(body.value())) : nullptr;
}

Result<std::string> store_body(const EditorController& c, const model::TextureBody& body) {
    const std::vector<u8> bytes = ecmat_detail::ectex_bytes(body);
    Result<model::Sha256> sha = persist::sha256(bytes);
    if (!sha.has_value()) return Result<std::string>(std::vector<Diagnostic>(sha.diagnostics().begin(), sha.diagnostics().end()));
    const std::string hex = persist::sha256_hex(sha.value());
    const fs::path store = mated::source_store(c.session().project_path());
    const fs::path stored = store / (hex + ".ectex");
    std::error_code ec;
    if (fs::is_regular_file(stored, ec)) return hex;
    fs::create_directories(store, ec);
    fs::path temp = stored;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return refused_result<std::string>("MAT.LAYERS.WRITE", "The original map could not be kept in " + echo::path_utf8(store) + ".");
        }
    }
    fs::rename(temp, stored, ec);
    if (ec && !fs::is_regular_file(stored, ec)) return refused_result<std::string>("MAT.LAYERS.WRITE", "The original map could not be kept.");
    return hex;
}

// A made body bound to the slot: an imported material takes it as a named texture, the others as a stamp-less import
// (no source file, so no Reload).
Status bind_made(EditorController& c, const codecs::MaterialRef& target, Symbol64 input, importers::TextureImportResult made) {
    const model::Resource* material = model::find_resource(c.document(), *target.document);
    if (material == nullptr) return refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project.");
    const u64 body_hash = texture_body_hash(made.body);
    if (std::holds_alternative<model::MaterialBody>(material->body)) {
        const std::string map = c.session().export_map_name();
        for (u32 n = 0;; ++n) {
            Result<keys::MapScopedKey> key = keys::map_scoped(map, "tex/layers_", foundation::HexKey(body_hash), "/" + std::to_string(n));
            if (!key.has_value()) return refused("TEX.SLOT.NAME", "This map has no name to file the made texture under. Name the map first.");
            const u64 candidate = static_cast<u64>(key.value().hash);
            if (texture_named(c.document(), candidate) == nullptr)
                return mated::bind_body_texture(c, *target.document, input, candidate, std::move(made.body), CommandId{});
        }
    }
    EditorController::SlotImport imported{fs::path{} / foundation::HexKey(body_hash, foundation::kLayersPng), SourceStamp{}, std::move(made)};
    return c.replace_material_texture(target, codecs::EditScope::Everywhere, input, std::move(imported));
}

importers::TextureImportResult as_import(const model::TextureBody& body) {
    importers::TextureImportResult r;
    r.body = body;
    if (!body.mips.empty()) r.source_width = body.mips.back().width, r.source_height = body.mips.back().height;
    return r;
}

importers::RecipeImage to_image(Result<importers::DecodedMip> mip) {
    importers::RecipeImage out;
    if (!mip.has_value()) return out;
    out.width = mip.value().width;
    out.height = mip.value().height;
    out.rgba = std::move(mip.value().rgba);
    return out;
}

}  // namespace

std::vector<PaintLayer> material_paint_layers(const EditorController& c, ResourceId id) {
    const model::Resource* material = model::find_resource(c.document(), id);
    const mated::LayerRecord* record = material != nullptr ? current_record(c, *material) : nullptr;
    return record != nullptr ? paint_layers_from_text(c, record->stack) : std::vector<PaintLayer>{};
}

Result<std::shared_ptr<const PaintLayerPlan>> plan_paint_layers(const EditorController& c, ResourceId id, std::vector<PaintLayer> layers) {
    using Plan = std::shared_ptr<const PaintLayerPlan>;
    if (layers.size() > kMaxPaintLayers) return refused_result<Plan>("MAT.LAYERS.TOO_MANY", "A material takes at most 16 paint layers.");
    const model::Resource* material = model::find_resource(c.document(), id);
    Result<MaterialGraph> graph = material_graph(c, id);
    if (material == nullptr || !graph.has_value()) {
        if (!graph.has_value() && !graph.diagnostics().empty()) return Result<Plan>(std::vector<Diagnostic>(graph.diagnostics().begin(), graph.diagnostics().end()));
        return refused_result<Plan>("MAT.LAYERS.STOCK", "Make a copy first: paint layers go into this project's own copy of a material.");
    }
    auto plan = std::make_shared<PaintLayerPlan>();
    plan->material = id;
    plan->key = graph.value().summary.key;
    plan->graph = std::move(graph.value());
    plan->revision = c.edit_revision();
    plan->previous = material_paint_layers(c, id);
    for (PaintLayer& l : layers) l.opacity = clamp01(l.opacity), l.src.channel = std::min<u8>(l.src.channel, 3);
    plan->layers = std::move(layers);

    mated::LayerRecord* record = current_record(c, *material);
    auto bodies = std::make_shared<std::unordered_map<u64, std::shared_ptr<const model::TextureBody>>>();
    const auto keep_document_body = [&](u64 name) {
        if (bodies->contains(name)) return;
        if (const model::Resource* t = texture_named(c.document(), name))
            if (const auto* body = std::get_if<model::TextureBody>(&t->body)) bodies->emplace(name, std::make_shared<const model::TextureBody>(*body));
    };

    const auto touch = [&](codecs::InputRole role, bool painted) {
        const Socket* s = slot_socket(plan->graph, role);
        if (s == nullptr) return true;
        const Symbol64 input = *socket_input(*s);
        for (LayerSlotPlan& existing : plan->slots)
            if (existing.input == input) {
                existing.painted |= painted;
                return true;
            }
        LayerSlotPlan slot;
        slot.input = input;
        slot.socket = s->id;
        slot.painted = painted;
        slot.base = s->bound;
        mated::LayerBaseRecord* base = nullptr;
        if (record != nullptr)
            for (mated::LayerBaseRecord& b : record->bases)
                if (b.input == static_cast<u64>(input)) base = &b;
        if (base != nullptr) {
            slot.base = base->binding;
            slot.base_sha = base->sha;
            slot.base_body = base->body != nullptr ? base->body : stored_body(c, base->sha);
            if (base->body == nullptr) base->body = slot.base_body;
            const std::optional<u64> name = bound_key(slot.base);
            if (is_document_map(slot.base) && slot.base_body == nullptr && !(name && texture_named(c.document(), *name))) {
                plan->notes.push_back(info("MAT.LAYERS.BASE_LOST", s->label + ": the map under the layers is gone, so the current map is the base now."));
                slot.base = s->bound;
                slot.base_sha.clear();
            }
        }
        if (is_document_map(slot.base)) {
            const std::optional<u64> name = bound_key(slot.base);
            if (name && slot.base_body != nullptr) bodies->emplace(*name, slot.base_body);
            else if (name) {
                keep_document_body(*name);
                if (const auto it = bodies->find(*name); it != bodies->end()) slot.base_body = it->second;
            }
        }
        Result<RecipeSlotFormat> format = recipe_slot_format(c, codecs::MaterialRef{plan->key, id}, input);
        if (!format.has_value()) return false;
        slot.format = std::move(format.value());
        plan->slots.push_back(std::move(slot));
        return true;
    };
    for (const PaintLayer& l : plan->layers)
        if (!touch(role_of(l.target), true))
            return refused_result<Plan>("MAT.LAYERS.SLOT", "\"" + l.name + "\": this material's " + target_text(l.target) + " map cannot take a made map.");
    for (const PaintLayer& l : plan->previous) touch(role_of(l.target), false);

    u32 side = 0;
    for (const LayerSlotPlan& slot : plan->slots) {
        if (!slot.painted) continue;
        for (Socket& s : plan->graph.sockets)
            if (s.id == slot.socket) s.bound = slot.base;
        side = std::max(side, slot.format.default_side);
        if (slot.base_body != nullptr && !slot.base_body->mips.empty()) side = std::max(side, std::max(slot.base_body->mips.back().width, slot.base_body->mips.back().height));
    }
    side = std::min(side == 0 ? 1024u : side, importers::kRecipeMaxSide);
    plan->full = {side, side};

    for (const PaintLayer& l : plan->layers) {
        if (l.src.kind == LayerSourceKind::Texture || l.src.kind == LayerSourceKind::TextureChannel) keep_document_body(l.src.texture);
        if (l.mask)
            if (const model::Resource* m = model::find_resource(c.document(), *l.mask)) {
                plan->inputs.masks.emplace_back(*l.mask, static_cast<u64>(m->name));
                keep_document_body(static_cast<u64>(m->name));
            }
        if (l.src.kind == LayerSourceKind::EdgeWear)
            if (const Socket* bump = slot_socket(plan->graph, codecs::InputRole::Normal))
                if (const std::optional<u64> name = bound_key(bump->bound)) keep_document_body(*name);
    }
    plan->inputs.maps.stock = [bodies, corpus = recipe_inputs(c).stock](u64 key, u32 width, u32 height, importers::RecipeImage& out) {
        if (const auto it = bodies->find(key); it != bodies->end()) {
            out = to_image(importers::decode_body_mip(*it->second, std::max(width, height)));
            return out.width != 0;
        }
        return corpus && corpus(key, width, height, out);
    };
    return Plan(std::move(plan));
}

std::shared_ptr<BakedLayers> bake_paint_layers(const PaintLayerPlan& plan, u32 preview_side, const std::atomic<bool>* cancel) {
    auto baked = std::make_shared<BakedLayers>();
    Size size = plan.full;
    if (preview_side != 0) {
        const u32 side = std::max(1u, std::min(preview_side, std::max(size.width, size.height)));
        size = {std::max(1u, size.width * side / std::max(size.width, size.height)), std::max(1u, size.height * side / std::max(size.width, size.height))};
    }
    baked->result = composite(plan.graph, plan.layers, size, plan.inputs, cancel);
    baked->result.notes.insert(baked->result.notes.begin(), plan.notes.begin(), plan.notes.end());
    if (preview_side != 0 || baked->result.cancelled) return baked;
    for (const CompositeMap& m : baked->result.maps) {
        const auto slot = std::ranges::find(plan.slots, m.input, &LayerSlotPlan::input);
        if (slot == plan.slots.end()) continue;
        importers::PixelImportRequest request;
        request.width = m.image.width;
        request.height = m.image.height;
        request.rgba = m.image.rgba;
        request.linear = false;
        request.dxgi_format = slot->format.dxgi_format;
        request.census_slot = slot->format.census;
        request.role = slot->format.role;
        request.bc7_quality = codecs::BcQuality::Fast;
        Result<importers::TextureImportResult> encoded = importers::import_texture_pixels(request);
        if (!encoded.has_value()) {
            baked->error = encoded.diagnostics().empty() ? "A layered map could not be encoded." : encoded.diagnostics().front().message;
            baked->encoded.clear();
            return baked;
        }
        baked->encoded.emplace_back(m.input, std::move(encoded.value()));
    }
    return baked;
}

Status install_paint_layers(EditorController& c, const PaintLayerPlan& plan, BakedLayers& baked) {
    if (c.edit_revision() != plan.revision)
        return refused("MAT.LAYERS.STALE", "The material changed while its layers were baking; nothing changed.");
    if (!baked.error.empty()) return refused("MAT.LAYERS.ENCODE", baked.error);
    if (baked.result.cancelled) return refused("MAT.LAYERS.STALE", "The bake was replaced by a newer edit; nothing changed.");
    if (plan.layers == plan.previous) return {};   // the stack it has: no write, so no copy and no step

    std::vector<mated::LayerBaseRecord> bases;
    for (const LayerSlotPlan& slot : plan.slots) {
        if (!slot.painted || !std::ranges::any_of(baked.encoded, [&](const auto& e) { return e.first == slot.input; })) continue;
        mated::LayerBaseRecord base{static_cast<u64>(slot.input), slot.base, slot.base_sha, slot.base_body};
        if (is_document_map(base.binding) && base.sha.empty() && base.body != nullptr) {
            Result<std::string> sha = store_body(c, *base.body);
            if (sha.has_value()) base.sha = std::move(sha.value());   // else kept in memory: this session can still restore it
        }
        bases.push_back(std::move(base));
    }

    const std::string label = plan.layers.empty() ? "Clear paint layers" : "Paint layers";
    MaterialAction action(c, label);
    // ER-15: a converted game material's first write moves it to the map's own copy, so every write names that.
    const Result<EditableMaterial> own = take_editable(c, plan.material, label);
    if (!own.has_value()) return Status(std::vector<Diagnostic>(own.diagnostics().begin(), own.diagnostics().end()));
    const Result<ResourceId> target = write_target(c, own.value());
    if (!target.has_value()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
    const model::Resource* editable = model::find_resource(c.document(), target.value());
    const codecs::MaterialRef ref{editable != nullptr ? static_cast<u64>(editable->name) : plan.key, target.value()};
    std::vector<std::pair<u64, u64>> made;
    for (auto& [input, encoded] : baked.encoded) {
        const u64 hash = texture_body_hash(encoded.body);
        if (Status bound = bind_made(c, ref, input, std::move(encoded)); !bound.ok()) return bound;
        made.emplace_back(static_cast<u64>(input), hash);
    }
    for (const LayerSlotPlan& slot : plan.slots) {
        if (slot.painted && std::ranges::any_of(made, [&](const auto& m) { return m.first == static_cast<u64>(slot.input); })) continue;
        Status restored;
        if (is_document_map(slot.base) && slot.base_body != nullptr) {
            restored = bind_made(c, ref, slot.input, as_import(*slot.base_body));
        } else {
            SocketWrite write{slot.socket};
            if (slot.base && slot.base->kind == SocketKeyKind::Map) write.bound = slot.base;
            else write.texture = "default";
            restored = set_material(c, *ref.document, std::span<const SocketWrite>(&write, 1));
        }
        if (!restored.ok()) return restored;
    }
    action.commit();
    baked.encoded.clear();

    if (!made.empty()) {
        const model::Resource* material = model::find_resource(c.document(), *ref.document);
        for (const auto& [input, hash] : made)
            if (const model::Resource* bound = mated::slot_texture(c, ref, Symbol64{input})) mated::remember_body_hash(c, *bound, hash);
        mated::sidecar(c).layers.push_back({material != nullptr ? static_cast<u64>(material->name) : 0, std::move(made), std::move(bases),
                                            paint_layers_to_text(c, plan.layers)});
    }
    Status out;
    for (const Diagnostic& d : baked.result.notes) out.add(d);
    return out;
}

Status set_paint_layers(EditorController& c, ResourceId id, std::vector<PaintLayer> layers) {
    Result<std::shared_ptr<const PaintLayerPlan>> plan = plan_paint_layers(c, id, std::move(layers));
    if (!plan.has_value()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    if (plan.value()->layers == plan.value()->previous) return {};
    std::shared_ptr<BakedLayers> baked = bake_paint_layers(*plan.value(), 0);
    return install_paint_layers(c, *plan.value(), *baked);
}

// ── The baker. One worker; a newer preview or commit cancels the one in flight.
struct PaintLayerBaker::State {
    std::mutex                              mutex;
    std::condition_variable                 wake;
    std::thread                             worker;
    bool                                    stop{};
    std::shared_ptr<const PaintLayerPlan>   preview_request, commit_request;
    std::shared_ptr<const PaintLayerPlan>   preview_running, commit_running;
    std::shared_ptr<BakedLayers>            preview_done, commit_done;
    std::shared_ptr<const PaintLayerPlan>   commit_done_plan;
    std::atomic<bool>                       has_result{false}, cancel_preview{false}, cancel_commit{false};
    std::shared_ptr<const PaintLayerPlan>   last_plan;      // UI thread: reused while the material and revision hold
    std::shared_ptr<const PaintLayerPlan>   last_preview;   // UI thread
    std::vector<LayerThumb>                 thumbs;
    std::string                             error;

    void run() {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return stop || preview_request || commit_request; });
            if (stop) return;
            const bool full = commit_request != nullptr;
            std::shared_ptr<const PaintLayerPlan> plan = std::exchange(full ? commit_request : preview_request, nullptr);
            (full ? commit_running : preview_running) = plan;
            std::atomic<bool>& cancel = full ? cancel_commit : cancel_preview;
            cancel = false;
            lock.unlock();
            std::shared_ptr<BakedLayers> baked = bake_paint_layers(*plan, full ? 0 : kLayerPreviewSide, &cancel);
            lock.lock();
            (full ? commit_running : preview_running) = nullptr;
            if (baked->result.cancelled) continue;
            if (full) commit_done = std::move(baked), commit_done_plan = std::move(plan);
            else preview_done = std::move(baked);
            has_result.store(true, std::memory_order_release);
        }
    }
};

namespace {

// Equal when only values changed (opacity, colours, scales): the cached plan's slots and copied maps still serve.
bool same_inputs(std::span<const PaintLayer> a, std::span<const PaintLayer> b) {
    return std::ranges::equal(a, b, [](const PaintLayer& x, const PaintLayer& y) {
        return x.target == y.target && x.mask == y.mask && x.src.kind == y.src.kind && x.src.texture == y.src.texture;
    });
}

std::shared_ptr<const PaintLayerPlan> plan_for(PaintLayerBaker::State& s, const EditorController& c, ResourceId id, std::vector<PaintLayer> layers) {
    const std::shared_ptr<const PaintLayerPlan>& last = s.last_plan;
    if (last != nullptr && last->material == id && last->revision == c.edit_revision() && same_inputs(last->layers, layers)) {
        auto next = std::make_shared<PaintLayerPlan>(*last);
        next->layers = std::move(layers);
        for (PaintLayer& l : next->layers) l.opacity = clamp01(l.opacity), l.src.channel = std::min<u8>(l.src.channel, 3);
        s.last_plan = next;
        return next;
    }
    return nullptr;
}

void make_thumbs(const CompositeResult& r, std::vector<LayerThumb>& out) {
    out.clear();
    for (const CompositeMap& m : r.maps) {
        LayerThumb& t = out.emplace_back();
        t.input = m.input;
        t.role = m.role;
        t.rgba8.resize(std::size_t(kLayerThumbSide) * kLayerThumbSide);
        for (u32 y = 0; y < kLayerThumbSide; ++y)
            for (u32 x = 0; x < kLayerThumbSide; ++x) {
                const std::size_t sx = std::size_t(x) * m.image.width / kLayerThumbSide, sy = std::size_t(y) * m.image.height / kLayerThumbSide;
                const f32* p = &m.image.rgba[(sy * m.image.width + sx) * 4];
                const auto to8 = [](f32 v) { return static_cast<u32>(std::lround(clamp01(v) * 255.f)); };
                t.rgba8[std::size_t(y) * kLayerThumbSide + x] = to8(p[0]) | to8(p[1]) << 8 | to8(p[2]) << 16 | 0xFFu << 24;
            }
    }
}

}  // namespace

PaintLayerBaker::PaintLayerBaker() : s_(std::make_shared<State>()) {
    s_->worker = std::thread([state = s_.get()] { state->run(); });
}

PaintLayerBaker::~PaintLayerBaker() { stop(); }

void PaintLayerBaker::stop() {
    {
        const std::lock_guard lock(s_->mutex);
        s_->stop = true;
        s_->cancel_preview = true;
        s_->cancel_commit = true;
    }
    s_->wake.notify_all();
    if (s_->worker.joinable()) s_->worker.join();
}

void PaintLayerBaker::preview_plan(std::shared_ptr<const PaintLayerPlan> plan) {
    if (plan == nullptr) return;
    s_->last_preview = plan;
    {
        const std::lock_guard lock(s_->mutex);
        s_->preview_request = std::move(plan);
        if (s_->preview_running != nullptr) s_->cancel_preview = true;
    }
    s_->wake.notify_one();
}

void PaintLayerBaker::preview(const EditorController& c, ResourceId id, std::vector<PaintLayer> layers) {
    std::shared_ptr<const PaintLayerPlan> plan = plan_for(*s_, c, id, layers);
    if (plan == nullptr) {
        Result<std::shared_ptr<const PaintLayerPlan>> planned = plan_paint_layers(c, id, std::move(layers));
        if (!planned.has_value()) {
            s_->error = planned.diagnostics().empty() ? std::string() : planned.diagnostics().front().message;
            return;
        }
        plan = s_->last_plan = std::move(planned.value());
    }
    preview_plan(std::move(plan));
}

void PaintLayerBaker::commit(EditorController& c, ResourceId id, std::vector<PaintLayer> layers) {
    std::shared_ptr<const PaintLayerPlan> plan = plan_for(*s_, c, id, layers);
    if (plan == nullptr) {
        Result<std::shared_ptr<const PaintLayerPlan>> planned = plan_paint_layers(c, id, std::move(layers));
        if (!planned.has_value()) {
            s_->error = planned.diagnostics().empty() ? std::string() : planned.diagnostics().front().message;
            return;
        }
        plan = std::move(planned.value());
    }
    s_->error.clear();
    {
        const std::lock_guard lock(s_->mutex);
        s_->preview_request = nullptr;
        if (s_->preview_running != nullptr) s_->cancel_preview = true;
        if (s_->commit_running != nullptr) s_->cancel_commit = true;
        s_->commit_request = nullptr;
    }
    if (plan->layers == plan->previous) return;
    if (u64(plan->full.width) * plan->full.height <= kLayerInlineTexels) {
        std::shared_ptr<BakedLayers> baked = bake_paint_layers(*plan, 0);
        make_thumbs(baked->result, s_->thumbs);
        const Status installed = install_paint_layers(c, *plan, *baked);
        if (!installed.ok()) s_->error = installed.diagnostics().front().message;
        s_->last_plan = nullptr;
        return;
    }
    {
        const std::lock_guard lock(s_->mutex);
        s_->commit_request = std::move(plan);
    }
    s_->wake.notify_one();
}

void PaintLayerBaker::poll(EditorController& c) {
    if (g_composite_mutant == CompositeMutant::EveryFrame && s_->last_preview != nullptr) make_thumbs(bake_paint_layers(*s_->last_preview, kLayerPreviewSide)->result, s_->thumbs);
    if (!s_->has_result.load(std::memory_order_acquire)) return;
    std::shared_ptr<BakedLayers>     preview, committed;
    std::shared_ptr<const PaintLayerPlan> plan;
    {
        const std::lock_guard lock(s_->mutex);
        preview = std::exchange(s_->preview_done, nullptr);
        committed = std::exchange(s_->commit_done, nullptr);
        plan = std::exchange(s_->commit_done_plan, nullptr);
        s_->has_result.store(false, std::memory_order_relaxed);
    }
    if (preview != nullptr) make_thumbs(preview->result, s_->thumbs);
    if (committed == nullptr || plan == nullptr) return;
    make_thumbs(committed->result, s_->thumbs);
    const Status installed = install_paint_layers(c, *plan, *committed);
    s_->last_plan = nullptr;
    if (installed.ok()) return;
    // Another edit landed while the bake ran. When it left this material's stack alone, bake again over the new state.
    if (installed.diagnostics().front().code == "MAT.LAYERS.STALE" && material_paint_layers(c, plan->material) == plan->previous) {
        commit(c, plan->material, plan->layers);
        return;
    }
    s_->error = installed.diagnostics().front().message;
}

bool PaintLayerBaker::busy() const noexcept {
    const std::lock_guard lock(s_->mutex);
    return s_->preview_request || s_->commit_request || s_->preview_running || s_->commit_running;
}

bool PaintLayerBaker::commit_pending() const noexcept {
    const std::lock_guard lock(s_->mutex);
    return s_->commit_request || (s_->commit_running && !s_->cancel_commit) || s_->commit_done;
}

bool PaintLayerBaker::wait_idle_for_test(int milliseconds) {
    for (int waited = 0; waited < milliseconds; waited += 2) {
        if (!busy()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !busy();
}

const std::vector<LayerThumb>& PaintLayerBaker::thumbs() const noexcept { return s_->thumbs; }
const std::string&             PaintLayerBaker::last_error() const noexcept { return s_->error; }

}  // namespace echo::ui
