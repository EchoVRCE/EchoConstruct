#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/foundation/id_name.hpp>

namespace echo::codecs {
// Declared again, for callers, in <ui/screen_edits.hpp> until ui_canvas_add.hpp takes them.
inline constexpr u64 kAuthoredDonor = ~u64{0};
inline constexpr std::string_view kGivenNamePath = "+name";
inline constexpr std::string_view kWrapPath = "+wrap", kOrderPath = "+order";
inline constexpr u32 kAuthoredMaxSide = 16384, kAuthoredMaxMode = 4;
struct AuthoredCanvas {
    u32 width{}, height{}, mode{};
    f32 pivot_x{0.5f}, pivot_y{0.5f};
    u32 facing{};
    u64 header_tag{};   // 0: the tag 269 of 277 stock canvases carry; else the stock canvas's own
    u32 header_36{};    // header +36, copied from the stock canvas: its meaning is not read, so it is kept, never chosen
};
std::string_view canvas_authored_path() noexcept;
std::vector<u8> encode_authored_canvas(const AuthoredCanvas&);
Result<AuthoredCanvas> decode_authored_canvas(std::span<const u8>);
UiCanvas author_canvas(const AuthoredCanvas&);
const model::CanvasFieldEdit* authored_marker(std::span<const model::CanvasFieldEdit>);
std::optional<AuthoredCanvas> authored_like(std::span<const u8> stock);
void set_authored_pivot_mutant_for_test(bool drop) noexcept;
void set_authored_header_mutant_for_test(bool drop) noexcept;
void author_header_counts(UiCanvas&);
}  // namespace echo::codecs

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace echo::codecs {
namespace {

// Unnamed prim bytes the add writes, each checked on all 7904 stock prims: the anchors (+36) and offsets (+52)
// the game resolves the rect from, the authored position (+76, equal to the offsets' x0, y0), the child count
// (+100) and the prim's order among its siblings (+104).
constexpr std::size_t kAnchorsAt = 36, kOffsetsAt = 52, kPositionAt = 76, kChildrenAt = 100, kSiblingOrderAt = 104;
constexpr u32 kAddMagic = 0x31444441;   // "ADD1"
constexpr std::size_t kAddBytes = 48;   // magic, kind, donor canvas, donor prim, rect, flags, resource
constexpr u32 kAddButton = 1;           // flags: a button copy (records written before the flag hold 0 there)

std::vector<Diagnostic> refuse(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, std::nullopt}};
}

template <class T>
void put(std::span<u8> bytes, std::size_t at, T v) { std::memcpy(bytes.data() + at, &v, sizeof v); }
template <class T>
T get(std::span<const u8> bytes, std::size_t at) {
    T v;
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

std::string_view kind_word(u32 kind) {
    switch (static_cast<UiPrimType>(kind)) {
        case UiPrimType::Text: return "text";
        case UiPrimType::Group: return "panel";
        case UiPrimType::Sprite: return "image";
        default: return {};
    }
}

u64 behaviour_type(std::string_view name) {
    for (const auto& [type, type_name] : ui_behaviour_types())
        if (type_name == name) return type;
    return 0;
}

bool usable_donor(const UiPrimitive& p, u32 kind) {
    if (p.type != kind) return false;
    if (kind == static_cast<u32>(UiPrimType::Group)) return p.resource == 0;
    if (kind == static_cast<u32>(UiPrimType::Sprite)) return p.resource != 0 && p.resource != ~u64{0};
    return kind == static_cast<u32>(UiPrimType::Text);
}

// Authored units per canvas pixel on each axis: offsets live in authored units, the doc's rects in pixels.
std::array<f32, 2> authored_per_pixel(const UiCanvas& c) {
    const std::array<f32, 2> authored = ui_canvas_authored_size(c);
    return {c.width != 0 ? authored[0] / static_cast<f32>(c.width) : 1.f, c.height != 0 ? authored[1] / static_cast<f32>(c.height) : 1.f};
}

std::vector<Diagnostic> copy_of(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

std::vector<u8> f32_bytes(std::span<const f32> v) {
    std::vector<u8> out(v.size() * sizeof(f32));
    std::memcpy(out.data(), v.data(), out.size());
    return out;
}

// A canvas written without a stock file. Every value below is either derived from the canvas's own tables by a rule
// that reproduces all 277 stock headers (roots, drawables) or the 177 stock canvases holding only text, panels and
// images (vertices, indices), or is the one value every stock file or every stock text prim carries.
constexpr std::string_view kAuthoredPath = "+authored";
constexpr u32 kAuthoredMagic = 0x31425541;   // "AUB1"
// magic, width, height, mode; then pivot x, pivot y, facing when they are not 0.5, 0.5, 0 (records written before
// those existed are the short form); then the header tag and the +36 word when the stock canvas's are not the common
// tag and 0 (the kept form).
constexpr std::size_t kAuthoredBytes = 16, kAuthoredPlacedBytes = 28, kAuthoredKeptBytes = 40;
constexpr std::size_t kHeaderFacingAt = 32, kHeader36At = 36;
bool g_authored_pivot_dropped = false;
bool g_authored_header_dropped = false;
constexpr u64 kHeaderTag = 0x41d2c43c1435060dull;          // 269 of 277 stock canvases
constexpr u64 kStockFont = 0xdbcd462f8d9f0512ull;          // the font 1582 of 1611 stock texts name
constexpr std::size_t kHeaderRootsAt = 8, kHeaderAuthoredSizeAt = 20, kHeaderModeAt = 28, kHeaderDrawablesAt = 40,
                      kHeaderVerticesAt = 44, kHeaderIndicesAt = 48, kHeaderScaleAt = 52, kHeaderPivotAt = 68;
constexpr std::size_t kPrimPivotAt = 68, kTextConstAt = 192, kTextOnesAt = 200, kTextSymbolAt = 216;
constexpr std::size_t kDescAt[6] = {80, 136, 192, 256, 312, 368};
constexpr std::size_t kDescStride[6] = {224, 88, 24, 4, 1, 24};
constexpr std::size_t kDescBytes = 8, kDescOne = 28, kDescStep = 32, kDescCapacity = 40;
constexpr u32 kTableStep = 32;
constexpr u32 kAuthoredFontSize = 48;

bool authored_add(const CanvasElementAdd& add) { return add.donor_canvas == kAuthoredDonor && !add.button; }

UiPrimitive author_prim(const CanvasElementAdd& add) {
    UiPrimitive p;
    const std::span<u8> raw(p.unnamed);
    p.type = add.kind;
    put(raw, kPrimPivotAt, 0.5f);
    put(raw, kPrimPivotAt + 4, 0.5f);
    std::fill(std::begin(p.rgba), std::end(p.rgba), 1.f);
    if (add.kind == static_cast<u32>(UiPrimType::Text)) {
        p.resource = kStockFont;
        p.align[0] = p.align[1] = 0.5f;
        p.font_size = kAuthoredFontSize;
        // What 1567 of 1611 stock texts hold as their shadow, and all 1611 at +192, +196 and +200..+223.
        const f32 shadow = std::bit_cast<f32>(u32{0x3f48c8c9});
        p.shadow_rgba[0] = p.shadow_rgba[1] = p.shadow_rgba[2] = shadow;
        p.shadow_rgba[3] = 1.f;
        p.line_height = std::bit_cast<f32>(u32{0x41d2d53c});
        put(raw, kTextConstAt, u32{0x1e30130c});
        for (std::size_t i = 0; i < 4; ++i) put(raw, kTextOnesAt + 4 * i, ~u32{0});
        put(raw, kTextSymbolAt, u64{0x89423fb49877eeadull});
    }
    return p;
}

void refresh_authored_header(UiCanvas& c) {
    const std::span<u8> h(c.header_unnamed);
    u32 roots = 0, drawables = 0, quads = 0;
    for (const UiPrimitive& p : c.prims) {
        roots += p.parent == -1;
        if (p.type == static_cast<u32>(UiPrimType::Text)) quads += std::max<u32>(p.text_capacity, 1) - 1;
        else ++quads;
        drawables += p.type == static_cast<u32>(UiPrimType::Sprite);
    }
    put(h, kHeaderRootsAt, roots);
    put(h, kHeaderDrawablesAt, drawables);
    put(h, kHeaderVerticesAt, quads * 4);
    put(h, kHeaderIndicesAt, quads * 6);
    const u64 counts[6] = {c.prims.size(), c.behaviours.size(), c.sprite_rects.size(), c.u32s.size(), c.pool.size(), c.pair_map.size()};
    for (std::size_t t = 0; t < 6; ++t) {
        // Stock tables reserve whole steps of 32 entries; the string pool is also found exactly full.
        const u64 capacity = t == 4 ? counts[t] : (counts[t] + kTableStep - 1) / kTableStep * kTableStep;
        put(h, kDescAt[t] + kDescCapacity, capacity);
        put(h, kDescAt[t] + kDescBytes, capacity * kDescStride[t]);
    }
}

}  // namespace

std::vector<u8> encode_element_add(const CanvasElementAdd& a) {
    std::vector<u8> out(kAddBytes, 0);
    const std::span<u8> o(out);
    put(o, 0, kAddMagic);
    put(o, 4, a.kind);
    put(o, 8, a.donor_canvas);
    put(o, 16, a.donor_prim);
    for (std::size_t i = 0; i < 4; ++i) put(o, 20 + 4 * i, a.rect[i]);
    put(o, 36, a.button ? kAddButton : u32{0});
    put(o, 40, a.resource);
    return out;
}

Result<CanvasElementAdd> decode_element_add(std::span<const u8> bytes) {
    if (bytes.size() != kAddBytes || get<u32>(bytes, 0) != kAddMagic) {
        return refuse("CANVAS.ADD.RECORD", "the added element's record is not one this editor writes ("
                                               + std::to_string(bytes.size()) + " bytes)");
    }
    CanvasElementAdd a;
    a.kind = get<u32>(bytes, 4);
    a.donor_canvas = get<u64>(bytes, 8);
    a.donor_prim = get<u32>(bytes, 16);
    for (std::size_t i = 0; i < 4; ++i) a.rect[i] = get<f32>(bytes, 20 + 4 * i);
    a.button = (get<u32>(bytes, 36) & kAddButton) != 0;
    a.resource = get<u64>(bytes, 40);
    return a;
}

std::string_view canvas_authored_path() noexcept { return kAuthoredPath; }

void set_authored_pivot_mutant_for_test(bool drop) noexcept { g_authored_pivot_dropped = drop; }
void set_authored_header_mutant_for_test(bool drop) noexcept { g_authored_header_dropped = drop; }

std::vector<u8> encode_authored_canvas(const AuthoredCanvas& a) {
    const bool kept = a.header_tag != 0 || a.header_36 != 0;
    const bool placed = kept || a.pivot_x != 0.5f || a.pivot_y != 0.5f || a.facing != 0;
    std::vector<u8> out(kept ? kAuthoredKeptBytes : placed ? kAuthoredPlacedBytes : kAuthoredBytes, 0);
    const std::span<u8> o(out);
    put(o, 0, kAuthoredMagic);
    put(o, 4, a.width);
    put(o, 8, a.height);
    put(o, 12, a.mode);
    if (placed) {
        put(o, 16, a.pivot_x);
        put(o, 20, a.pivot_y);
        put(o, 24, a.facing);
    }
    if (kept) {
        put(o, 28, a.header_tag != 0 ? a.header_tag : kHeaderTag);
        put(o, 36, a.header_36);
    }
    return out;
}

Result<AuthoredCanvas> decode_authored_canvas(std::span<const u8> bytes) {
    if ((bytes.size() != kAuthoredBytes && bytes.size() != kAuthoredPlacedBytes && bytes.size() != kAuthoredKeptBytes)
        || get<u32>(bytes, 0) != kAuthoredMagic) {
        return refuse("CANVAS.AUTHORED.RECORD", "the blank screen's record is not one this editor writes ("
                                                    + std::to_string(bytes.size()) + " bytes)");
    }
    AuthoredCanvas a{get<u32>(bytes, 4), get<u32>(bytes, 8), get<u32>(bytes, 12)};
    if (bytes.size() >= kAuthoredPlacedBytes) {
        a.pivot_x = get<f32>(bytes, 16);
        a.pivot_y = get<f32>(bytes, 20);
        a.facing  = get<u32>(bytes, 24);
    }
    if (bytes.size() == kAuthoredKeptBytes) {
        const u64 tag = get<u64>(bytes, 28);
        if (tag == 0) return refuse("CANVAS.AUTHORED.RECORD", "the blank screen's record names no header tag");
        a.header_tag = tag == kHeaderTag ? 0 : tag;
        a.header_36  = get<u32>(bytes, 36);
    }
    // Every stock pivot lies on the canvas and every stock facing is 0 or 1 (a NaN fails the comparison).
    const auto on_canvas = [](f32 v) { return v >= 0.f && v <= 1.f; };
    if (!on_canvas(a.pivot_x) || !on_canvas(a.pivot_y) || a.facing > 1) {
        return refuse("CANVAS.AUTHORED.RECORD", "the blank screen's record names a pivot or a facing no stock screen has");
    }
    if (a.width == 0 || a.height == 0 || a.width > kAuthoredMaxSide || a.height > kAuthoredMaxSide || a.mode > kAuthoredMaxMode) {
        return refuse("CANVAS.AUTHORED.RECORD", "the blank screen's record names a size or a kind of screen no stock screen has ("
                                                    + std::to_string(a.width) + " x " + std::to_string(a.height) + ")");
    }
    return a;
}

UiCanvas author_canvas(const AuthoredCanvas& a) {
    UiCanvas c;
    c.header_tag = a.header_tag != 0 && !g_authored_header_dropped ? a.header_tag : kHeaderTag;
    c.width = a.width;
    c.height = a.height;
    const std::span<u8> h(c.header_unnamed);
    put(h, kHeaderAuthoredSizeAt, a.width);
    put(h, kHeaderAuthoredSizeAt + 4, a.height);
    put(h, kHeaderModeAt, a.mode);
    for (std::size_t i = 0; i < 4; ++i) put(h, kHeaderScaleAt + 4 * i, 1.f);
    put(h, kHeaderFacingAt, g_authored_pivot_dropped ? u32{0} : a.facing);
    put(h, kHeader36At, g_authored_header_dropped ? u32{0} : a.header_36);
    put(h, kHeaderPivotAt, g_authored_pivot_dropped ? 0.5f : a.pivot_x);
    put(h, kHeaderPivotAt + 4, g_authored_pivot_dropped ? 0.5f : a.pivot_y);
    for (const std::size_t desc : kDescAt) {
        put(h, desc + kDescOne, u32{1});
        put(h, desc + kDescStep, kTableStep);
    }
    refresh_authored_header(c);
    return c;
}

void author_header_counts(UiCanvas& c) { refresh_authored_header(c); }

std::optional<AuthoredCanvas> authored_like(std::span<const u8> stock) {
    if (stock.size() < 432) return std::nullopt;
    // Only a canvas this reader decodes is written: a header tag it does not decode keeps the hiding fallback. The
    // tag and the +36 word are copied, because the screen object that shows the canvas is a copy of the stock one.
    const auto honest = [](std::span<const u8> bytes) {
        const Result<UiCanvas> read = decode_ui_canvas(bytes);
        return read.ok() && read.value().status == UiDecodeStatus::Honest;
    };
    if (!honest(stock)) return std::nullopt;
    const u64 tag = get<u64>(stock, 0);
    const AuthoredCanvas like{get<u32>(stock, 12),           get<u32>(stock, 16),               get<u32>(stock, kHeaderModeAt),
                              get<f32>(stock, kHeaderPivotAt), get<f32>(stock, kHeaderPivotAt + 4), get<u32>(stock, kHeaderFacingAt),
                              tag == kHeaderTag ? u64{0} : tag, get<u32>(stock, kHeader36At)};
    if (!decode_authored_canvas(encode_authored_canvas(like)).ok()) return std::nullopt;
    const std::vector<u8> ours = encode_ui_canvas(author_canvas(like));
    if (!honest(ours)) return std::nullopt;
    // Everything before the first table descriptor but the tag's neighbours the tables decide: roots, drawables,
    // vertices and indices; and the authored size, which this editor sets to the pixel size.
    const auto same = [&](std::size_t from, std::size_t to) { return std::memcmp(stock.data() + from, ours.data() + from, to - from) == 0; };
    const bool settings = same(0, kHeaderRootsAt) && same(kHeaderModeAt, kHeaderDrawablesAt) && same(kHeaderScaleAt, kDescAt[0]);
    if (!settings) return std::nullopt;
    return like;
}

const model::CanvasFieldEdit* authored_marker(std::span<const model::CanvasFieldEdit> edits) {
    const auto it = std::find_if(edits.begin(), edits.end(), [](const model::CanvasFieldEdit& e) { return e.path == kAuthoredPath; });
    return it == edits.end() ? nullptr : &*it;
}

std::vector<u8> encode_button_action(const ButtonAction& a) {
    std::vector<u8> out(17, 0);
    const std::span<u8> o(out);
    o[0] = static_cast<u8>(a.kind);
    put(o, 1, a.from);
    put(o, 9, a.to);
    return out;
}

Result<ButtonAction> decode_button_action(std::span<const u8> bytes) {
    const u8 kind = bytes.empty() ? 0 : bytes[0];
    if (bytes.size() != 17 || kind < static_cast<u8>(ButtonActionKind::Redirect) || kind > static_cast<u8>(ButtonActionKind::Replace)) {
        return refuse("CANVAS.ACTION.RECORD", "the button's action record is not one this editor writes ("
                                                  + std::to_string(bytes.size()) + " bytes)");
    }
    return ButtonAction{static_cast<ButtonActionKind>(kind), get<u64>(bytes, 1), get<u64>(bytes, 9)};
}

std::vector<u8> encode_unique_name(u64 name) {
    std::vector<u8> out(8, 0);
    put(std::span<u8>(out), 0, name);
    return out;
}

Result<u64> decode_unique_name(std::span<const u8> bytes) {
    if (bytes.size() != 8 || get<u64>(bytes, 0) == 0) {
        return refuse("CANVAS.UNIQUE.RECORD", "the button's unique-name record is not one this editor writes ("
                                                  + std::to_string(bytes.size()) + " bytes)");
    }
    return get<u64>(bytes, 0);
}

Result<std::vector<u8>> apply_unique_names(std::span<const u8> bytes, std::span<const model::CanvasFieldEdit> edits) {
    const auto unique = [](const model::CanvasFieldEdit& e) { return e.path == kUniqueButtonPath; };
    if (std::none_of(edits.begin(), edits.end(), unique)) return std::vector<u8>(bytes.begin(), bytes.end());
    Result<UiCanvas> decoded = decode_ui_canvas(bytes);
    if (!decoded.ok()) return copy_of(decoded.diagnostics());
    UiCanvas canvas = std::move(decoded.value());
    for (const model::CanvasFieldEdit& e : edits) {
        if (!unique(e)) continue;
        Result<u64> to = decode_unique_name(e.value);
        if (!to.ok()) return copy_of(to.diagnostics());
        const auto prim = std::find_if(canvas.prims.begin(), canvas.prims.end(), [&](const UiPrimitive& p) { return p.name == e.element; });
        if (prim == canvas.prims.end())
            return refuse("CANVAS.UNIQUE.ELEMENT", "this screen has no element " + canvas_element_shown(e.element) + " to make unique");
        if (std::any_of(canvas.prims.begin(), canvas.prims.end(), [&](const UiPrimitive& p) { return p.name == to.value(); }))
            return refuse("CANVAS.UNIQUE.NAME", "another element of this screen already has the name " + foundation::id_name(to.value(), foundation::IdKind::Element));
        prim->name = to.value();
    }
    return encode_ui_canvas(canvas);
}

Result<std::vector<std::array<f32, 4>>> canvas_layout_px(const CanvasDoc& doc) {
    Result<UiCanvas> canvas = decode_ui_canvas(doc.bytes);
    if (!canvas.ok()) return Result<std::vector<std::array<f32, 4>>>(copy_of(canvas.diagnostics()));
    const std::array<f32, 2> scale = authored_per_pixel(canvas.value());
    std::vector<std::array<f32, 4>> rects = ui_canvas_layout(canvas.value());
    for (std::array<f32, 4>& r : rects) {
        for (std::size_t k = 0; k < 4; ++k) r[k] /= scale[k % 2];
    }
    return Result<std::vector<std::array<f32, 4>>>(std::move(rects));
}

Result<std::vector<CanvasFieldWrite>> move_canvas_element(const CanvasDoc& doc, std::size_t element, const std::array<f32, 4>& to) {
    using Writes = Result<std::vector<CanvasFieldWrite>>;
    if (element >= doc.elements.size()) return Writes(refuse("CANVAS.NO_ELEMENT", "the screen has no element " + std::to_string(element)));
    if (!std::all_of(to.begin(), to.end(), [](f32 v) { return std::isfinite(v); }) || to[2] <= to[0] || to[3] <= to[1]) {
        return Writes(refuse("CANVAS.MOVE.RECT", "a screen element needs a width and a height"));
    }
    const CanvasElement& e = doc.elements[element];
    const auto field = [&](std::string_view path, u32 width) -> const CanvasField* {
        for (const CanvasField& f : e.fields) {
            if (f.path == path && f.width == width && std::size_t{f.offset} + width <= doc.bytes.size()) return &f;
        }
        return nullptr;
    };
    const auto floats = [&](const CanvasField& f) {
        std::array<f32, 4> v{};
        std::memcpy(v.data(), doc.bytes.data() + f.offset, f.width);
        return v;
    };
    const CanvasField* offsets_field = field("offsets", 16);
    if (offsets_field == nullptr) return Writes(refuse("CANVAS.NOT_PROVEN", "element " + foundation::id_name(e.name_sym, foundation::IdKind::Element) + " has no layout offsets"));
    Result<UiCanvas> canvas = decode_ui_canvas(doc.bytes);
    if (!canvas.ok()) return Writes(copy_of(canvas.diagnostics()));
    const std::array<f32, 2> scale = authored_per_pixel(canvas.value());
    const std::array<f32, 4> from = ui_canvas_layout(canvas.value())[element];

    std::array<f32, 4> delta_px{};
    for (std::size_t k = 0; k < 4; ++k) delta_px[k] = to[k] - from[k] / scale[k % 2];
    const std::array<f32, 4> old_offsets = floats(*offsets_field);
    std::array<f32, 4> offsets = old_offsets;
    for (std::size_t k = 0; k < 4; ++k) offsets[k] += delta_px[k] * scale[k % 2];

    std::vector<CanvasFieldWrite> writes;
    writes.push_back({"offsets", f32_bytes(offsets)});
    if (const CanvasField* position = field("position", 8)) {
        const std::array<f32, 4> old_position = floats(*position);
        if (old_position[0] == old_offsets[0] && old_position[1] == old_offsets[1]) {
            writes.push_back({"position", f32_bytes(std::span<const f32>(offsets.data(), 2))});
        }
    }
    if (const CanvasField* rect_field = field("rect", 16)) {
        std::array<f32, 4> rect = floats(*rect_field);
        for (std::size_t k = 0; k < 4; ++k) rect[k] += delta_px[k];
        writes.push_back({"rect", f32_bytes(rect)});
        if (field("size", 8)) {
            const std::array<f32, 2> size{rect[2] - rect[0], rect[3] - rect[1]};
            writes.push_back({"size", f32_bytes(size)});
        }
    }
    return Writes(std::move(writes));
}

std::optional<u32> donor_prim_of(const UiCanvas& canvas, u32 kind) {
    for (std::size_t i = 0; i < canvas.prims.size(); ++i) {
        if (usable_donor(canvas.prims[i], kind)) return static_cast<u32>(i);
    }
    return std::nullopt;
}

Result<UiCanvas> add_canvas_element(const UiCanvas& canvas, u64 name_sym, const CanvasElementAdd& add, const UiCanvas& donor) {
    const std::string_view word = kind_word(add.kind);
    if (word.empty()) {
        return refuse("CANVAS.ADD.KIND", "a screen can gain text, panels and images; prim type " + std::to_string(add.kind)
                                             + " is not one of them");
    }
    if (canvas.status != UiDecodeStatus::Honest) {
        return refuse("CANVAS.ADD.FRAMING", "this canvas's layout is not fully decoded, so nothing can be added to it");
    }
    if (name_sym == 0 || name_sym == ~u64{0}) return refuse("CANVAS.ADD.NAME", "the new element needs a name");
    if (std::any_of(canvas.prims.begin(), canvas.prims.end(), [&](const UiPrimitive& p) { return p.name == name_sym; })) {
        return refuse("CANVAS.ADD.NAME", "another element of this screen already has the name " + foundation::id_name(name_sym, foundation::IdKind::Element));
    }
    const bool written = authored_add(add);
    const bool donor_fits = written || (add.donor_prim < donor.prims.size() &&
                            (add.button ? donor.prims[add.donor_prim].type == add.kind : usable_donor(donor.prims[add.donor_prim], add.kind)));
    if (!donor_fits) {
        return refuse("CANVAS.ADD.DONOR", "prim " + std::to_string(add.donor_prim) + " of the stock canvas "
                                              + foundation::id_name(add.donor_canvas, foundation::IdKind::Asset) + " is not a stock " + std::string(word)
                                              + " to copy");
    }
    const auto& r = add.rect;
    if (!std::all_of(r.begin(), r.end(), [](f32 v) { return std::isfinite(v); }) || r[2] <= r[0] || r[3] <= r[1]) {
        return refuse("CANVAS.ADD.RECT", "the new " + std::string(word) + " needs a width and a height");
    }
    if (add.kind == static_cast<u32>(UiPrimType::Sprite) && (add.resource == ~u64{0} || (written && add.resource == 0))) {
        return refuse("CANVAS.ADD.IMAGE", "the new image names no texture");
    }
    const u64 pointer_interact = behaviour_type("R15PointerInteractBehavior");
    if (add.button && std::none_of(donor.behaviours.begin(), donor.behaviours.end(), [&](const UiBehaviour& b) {
            return b.prim == add.donor_prim && b.type == pointer_interact;
        })) {
        return refuse("CANVAS.ADD.NOT_BUTTON", "prim " + std::to_string(add.donor_prim) + " of the stock canvas "
                                                  + foundation::id_name(add.donor_canvas, foundation::IdKind::Asset) + " is not a button the pointer presses");
    }

    UiCanvas out = canvas;
    UiPrimitive p = written ? author_prim(add) : donor.prims[add.donor_prim];
    const i32 index = static_cast<i32>(out.prims.size());
    const auto roots = std::count_if(out.prims.begin(), out.prims.end(), [](const UiPrimitive& q) { return q.parent == -1; });
    const std::array<f32, 2> authored = ui_canvas_authored_size(out);
    const f32 sx = out.width != 0 ? authored[0] / static_cast<f32>(out.width) : 1.f;
    const f32 sy = out.height != 0 ? authored[1] / static_cast<f32>(out.height) : 1.f;
    const f32 offsets[4]{r[0] * sx, r[1] * sy, r[2] * sx, r[3] * sy};
    const std::span<u8> raw(p.unnamed);
    for (std::size_t i = 0; i < 4; ++i) {
        put(raw, kAnchorsAt + 4 * i, 0.f);
        put(raw, kOffsetsAt + 4 * i, offsets[i]);
    }
    put(raw, kPositionAt, offsets[0]);
    put(raw, kPositionAt + 4, offsets[1]);
    put(raw, kChildrenAt, i32{0});
    put(raw, kSiblingOrderAt, static_cast<i32>(roots));
    p.name = name_sym;
    p.parent = -1;
    p.index = index;
    std::copy(r.begin(), r.end(), p.rect);
    p.size[0] = r[2] - r[0];
    p.size[1] = r[3] - r[1];
    if (add.kind == static_cast<u32>(UiPrimType::Sprite) && add.resource != 0 && add.resource != p.resource) {
        p.resource = add.resource;
        p.uv[0] = 0.f, p.uv[1] = 0.f, p.uv[2] = 1.f, p.uv[3] = 1.f;
    }
    if (add.kind == static_cast<u32>(UiPrimType::Text)) {
        p.text_slot = static_cast<u32>(out.u32s.size());
        p.text_capacity = kAddedTextCapacity;
        out.u32s.push_back(static_cast<u32>(out.pool.size()));
        out.pool.append(kAddedTextCapacity, '\0');
    }
    out.prims.push_back(p);
    if (add.button) {
        // A behaviour addresses its prim by index alone; its payload names only its own states.
        for (const UiBehaviour& b : donor.behaviours) {
            if (b.prim != add.donor_prim) continue;
            UiBehaviour copy = b;
            copy.prim = static_cast<u32>(index);
            out.behaviours.push_back(std::move(copy));
        }
    }

    Result<UiCanvas> reread = decode_ui_canvas(encode_ui_canvas(out));
    if (!reread.ok()) return std::vector<Diagnostic>(reread.diagnostics().begin(), reread.diagnostics().end());
    if (reread.value().status != UiDecodeStatus::Honest) {
        return refuse("CANVAS.ADD.INVALID", "the screen with the new " + std::string(word) + " would not be a valid canvas: "
                                                + reread.value().status_reason);
    }
    return reread;
}

namespace {

constexpr std::size_t kWrapAt = 152;   // Text: the game's text draw breaks lines at the box while this word is not 0

std::optional<std::size_t> prim_named(const UiCanvas& c, u64 element) {
    const auto it = std::find_if(c.prims.begin(), c.prims.end(), [&](const UiPrimitive& p) { return p.name == element; });
    if (it == c.prims.end()) return std::nullopt;
    return static_cast<std::size_t>(it - c.prims.begin());
}

std::vector<Diagnostic> apply_wrap(UiCanvas& c, const model::CanvasFieldEdit& e) {
    const std::optional<std::size_t> prim = prim_named(c, e.element);
    if (!prim || c.prims[*prim].type != static_cast<u32>(UiPrimType::Text))
        return refuse("CANVAS.WRAP.ELEMENT", "this screen has no text " + canvas_element_shown(e.element) + " to wrap");
    if (e.value.size() != 1 || e.value[0] > 1) {
        return refuse("CANVAS.WRAP.RECORD", "the text's wrap record is not one this editor writes (" + std::to_string(e.value.size()) + " bytes)");
    }
    put(std::span<u8>(c.prims[*prim].unnamed), kWrapAt, u32{e.value[0]});
    return {};
}

bool holds(const UiCanvas& c, std::size_t ancestor, std::size_t prim) {
    i32 at = c.prims[prim].parent;
    for (std::size_t steps = 0; at >= 0 && static_cast<std::size_t>(at) < c.prims.size() && steps < c.prims.size(); ++steps) {
        if (static_cast<std::size_t>(at) == ancestor) return true;
        at = c.prims[static_cast<std::size_t>(at)].parent;
    }
    return false;
}

// Each +order record ranks its element among the elements that share its parent (0 draws first). set_order writes a
// rank for every element of the group that can move, so the group's order is the ranks themselves, whatever order the
// records were written in; ranked elements take their ranks and the rest fill the free places in file order. Only
// elements that hold none move: one that holds others keeps its subtree whole and the moved ones land around it. The
// sibling ranks at +104 follow the file order, as on every stock canvas the edit is offered on.
std::vector<Diagnostic> order_group(UiCanvas& c, i32 parent, const std::map<u64, u32>& rank_of, u64 element) {
    std::vector<bool> holds_others(c.prims.size(), false);
    for (const UiPrimitive& p : c.prims)
        if (p.parent >= 0 && static_cast<std::size_t>(p.parent) < c.prims.size()) holds_others[static_cast<std::size_t>(p.parent)] = true;
    std::vector<std::size_t> members;
    for (std::size_t i = 0; i < c.prims.size(); ++i)
        if (c.prims[i].parent == parent) members.push_back(i);
    for (std::size_t k = 0; k < members.size(); ++k) {
        if (get<i32>(c.prims[members[k]].unnamed, kSiblingOrderAt) != static_cast<i32>(k))
            return refuse("CANVAS.ORDER.UNREAD", "this screen keeps the draw order of " + canvas_element_shown(element) + "'s group in a way the editor does not read");
    }
    std::vector<std::pair<u32, std::size_t>> ranked;   // (rank, file place)
    std::vector<std::size_t> rest;
    for (std::size_t k = 0; k < members.size(); ++k) {
        const auto rank = rank_of.find(c.prims[members[k]].name);
        if (rank != rank_of.end() && !holds_others[members[k]]) ranked.emplace_back(rank->second, k);
        else rest.push_back(members[k]);
    }
    std::sort(ranked.begin(), ranked.end());
    std::vector<std::size_t> sequence;
    sequence.reserve(members.size());
    for (std::size_t place = 0, r = 0, f = 0; place < members.size(); ++place) {
        if (r < ranked.size() && (ranked[r].first <= place || f == rest.size())) sequence.push_back(members[ranked[r++].second]);
        else sequence.push_back(rest[f++]);
    }
    if (sequence == members) return {};

    std::vector<bool> moves(c.prims.size(), false);
    for (std::size_t m : members) moves[m] = !holds_others[m];
    std::map<std::size_t, std::vector<std::size_t>> before;   // by staying member: the moved ones drawn just before it
    std::vector<std::size_t> pending, trailing;
    std::optional<std::size_t> last_stay;
    for (std::size_t m : sequence) {
        if (moves[m]) {
            pending.push_back(m);
            continue;
        }
        before[m] = std::move(pending);
        pending.clear();
        last_stay = m;
    }
    trailing = std::move(pending);
    std::optional<std::size_t> tail_after;   // the last prim of the last staying member's subtree
    if (last_stay)
        for (std::size_t i = 0; i < c.prims.size(); ++i)
            if (i == *last_stay || holds(c, *last_stay, i)) tail_after = i;

    std::vector<std::size_t> order;
    order.reserve(c.prims.size());
    bool emitted = false;
    for (std::size_t i = 0; i < c.prims.size(); ++i) {
        if (moves[i]) {
            if (!last_stay && !emitted) order.insert(order.end(), sequence.begin(), sequence.end());
            emitted = true;
            continue;
        }
        if (const auto it = before.find(i); it != before.end()) order.insert(order.end(), it->second.begin(), it->second.end());
        order.push_back(i);
        if (tail_after && i == *tail_after) order.insert(order.end(), trailing.begin(), trailing.end());
    }

    std::vector<i32> to(c.prims.size());
    for (std::size_t k = 0; k < order.size(); ++k) to[order[k]] = static_cast<i32>(k);
    std::vector<UiPrimitive> prims;
    prims.reserve(order.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
        UiPrimitive p = c.prims[order[k]];
        p.index = static_cast<i32>(k);
        if (p.parent >= 0 && static_cast<std::size_t>(p.parent) < to.size()) p.parent = to[static_cast<std::size_t>(p.parent)];
        prims.push_back(p);
    }
    const i32 new_parent = parent >= 0 && static_cast<std::size_t>(parent) < to.size() ? to[static_cast<std::size_t>(parent)] : parent;
    i32 rank = 0;
    for (UiPrimitive& p : prims) {
        if (p.parent == new_parent) put(std::span<u8>(p.unnamed), kSiblingOrderAt, rank++);
    }
    for (UiBehaviour& b : c.behaviours) {
        if (b.prim < to.size()) b.prim = static_cast<u32>(to[b.prim]);
    }
    c.prims = std::move(prims);
    return {};
}

std::vector<Diagnostic> apply_orders(UiCanvas& c, std::span<const model::CanvasFieldEdit> edits) {
    std::map<u64, u32> rank_of;   // by element name
    std::vector<u64> named;
    for (const model::CanvasFieldEdit& e : edits) {
        if (e.path != kOrderPath) continue;
        const std::optional<std::size_t> prim = prim_named(c, e.element);
        if (!prim) return refuse("CANVAS.ORDER.ELEMENT", "this screen has no element " + canvas_element_shown(e.element) + " to reorder");
        if (e.value.size() != 4) {
            return refuse("CANVAS.ORDER.RECORD", "the element's draw-order record is not one this editor writes (" + std::to_string(e.value.size()) + " bytes)");
        }
        for (const UiPrimitive& p : c.prims)
            if (p.parent == static_cast<i32>(*prim))
                return refuse("CANVAS.ORDER.PARENT", "element " + canvas_element_shown(e.element) + " holds other elements, so it keeps its place in the draw order");
        rank_of[c.prims[*prim].name] = get<u32>(e.value, 0);
        named.push_back(e.element);
    }
    // Groups are found by name each time, because ordering one group renumbers the prims.
    std::vector<std::optional<u64>> done;   // each ordered group's parent by name; nullopt for the roots
    for (const u64 element : named) {
        const std::optional<std::size_t> prim = prim_named(c, element);
        if (!prim) continue;
        const i32 parent = c.prims[*prim].parent;
        const std::optional<u64> group =
            parent >= 0 && static_cast<std::size_t>(parent) < c.prims.size() ? std::optional<u64>(c.prims[static_cast<std::size_t>(parent)].name) : std::nullopt;
        if (std::find(done.begin(), done.end(), group) != done.end()) continue;
        done.push_back(group);
        std::vector<Diagnostic> refused = order_group(c, parent, rank_of, element);
        if (!refused.empty()) return refused;
    }
    return {};
}

}  // namespace

Result<CanvasDoc> apply_canvas_edits_doc(std::span<const u8> stock, u64 stock_id, std::span<const model::CanvasFieldEdit> edits,
                                         const CanvasBytesLookup& donors) {
    const bool adds = std::any_of(edits.begin(), edits.end(), [](const model::CanvasFieldEdit& e) { return e.path == kCanvasAddPath; });
    const model::CanvasFieldEdit* marker = authored_marker(edits);
    const bool restructures = std::any_of(edits.begin(), edits.end(), [](const model::CanvasFieldEdit& e) {
        return e.path == kWrapPath || e.path == kOrderPath;
    });
    std::vector<u8> base(stock.begin(), stock.end());
    if (adds || marker != nullptr || restructures) {
        UiCanvas canvas, stock_canvas;
        if (marker != nullptr) {
            // The stock file is not read: the screen's canvas is written from the record alone.
            Result<AuthoredCanvas> authored = decode_authored_canvas(marker->value);
            if (!authored.ok()) return std::vector<Diagnostic>(authored.diagnostics().begin(), authored.diagnostics().end());
            canvas = author_canvas(authored.value());
        } else {
            Result<UiCanvas> decoded = decode_ui_canvas(stock);
            if (!decoded.ok()) return std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end());
            canvas = std::move(decoded.value());
            stock_canvas = canvas;
        }
        std::map<u64, UiCanvas> donor_cache;
        for (const model::CanvasFieldEdit& e : edits) {
            if (e.path != kCanvasAddPath) continue;
            Result<CanvasElementAdd> add = decode_element_add(e.value);
            if (!add.ok()) return std::vector<Diagnostic>(add.diagnostics().begin(), add.diagnostics().end());
            const UiCanvas* donor = &stock_canvas;
            if (!authored_add(add.value()) && (marker != nullptr || add.value().donor_canvas != stock_id)) {
                auto found = donor_cache.find(add.value().donor_canvas);
                if (found == donor_cache.end()) {
                    std::optional<std::vector<u8>> bytes = donors ? donors(add.value().donor_canvas) : std::nullopt;
                    if (!bytes) {
                        return refuse("CANVAS.ADD.DONOR", "the game install has no canvas " + foundation::id_name(add.value().donor_canvas, foundation::IdKind::Asset)
                                                              + ", which the added element " + canvas_element_shown(e.element) + " copies");
                    }
                    Result<UiCanvas> d = decode_ui_canvas(*bytes);
                    if (!d.ok()) return std::vector<Diagnostic>(d.diagnostics().begin(), d.diagnostics().end());
                    found = donor_cache.emplace(add.value().donor_canvas, std::move(d.value())).first;
                }
                donor = &found->second;
            }
            Result<UiCanvas> grown = add_canvas_element(canvas, e.element, add.value(), *donor);
            if (!grown.ok()) return std::vector<Diagnostic>(grown.diagnostics().begin(), grown.diagnostics().end());
            canvas = std::move(grown.value());
        }
        for (const model::CanvasFieldEdit& e : edits) {
            std::vector<Diagnostic> refused = e.path == kWrapPath ? apply_wrap(canvas, e) : std::vector<Diagnostic>{};
            if (!refused.empty()) return refused;
        }
        if (std::vector<Diagnostic> refused = apply_orders(canvas, edits); !refused.empty()) return refused;
        const bool plain = std::all_of(canvas.prims.begin(), canvas.prims.end(), [](const UiPrimitive& p) { return !kind_word(p.type).empty(); });
        if (marker != nullptr && plain) refresh_authored_header(canvas);
        base = encode_ui_canvas(canvas);
    }
    Result<CanvasDoc> decoded = decode_canvas(base);
    if (!decoded.ok()) return decoded;
    CanvasDoc doc = std::move(decoded.value());
    std::vector<Diagnostic> healed;   // set_field's Infos (a text cut to fit, a NUL dropped) reach the export's report
    for (const model::CanvasFieldEdit& e : edits) {
        if (e.path == kCanvasAddPath || e.path == kButtonActionPath || e.path == kUniqueButtonPath || e.path == kAuthoredPath || e.path == kGivenNamePath ||
            e.path == kWrapPath || e.path == kOrderPath)
            continue;
        const model::FieldValue value{registry::ValueKind::Bytes, e.value};
        Status set = set_field(doc, e.element, e.path, value);
        if (!set.ok()) return std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end());
        healed.insert(healed.end(), set.diagnostics().begin(), set.diagnostics().end());
    }
    Result<CanvasDoc> out = std::move(doc);
    for (Diagnostic& d : healed) out.add(std::move(d));
    return out;
}

bool adds_button(std::span<const u8> value) {
    const Result<CanvasElementAdd> add = decode_element_add(value);
    return add.ok() && add.value().button;
}

bool actor_takes_button_presses(const model::Actor& actor) {
    static const CsNameHash pointer_interface = system_of_type("CR15PointerInterfaceCRWin10");
    return pointer_interface != CsNameHash{} &&
           std::any_of(actor.components.begin(), actor.components.end(),
                       [](const model::ComponentInstance& c) { return c.system == pointer_interface; });
}

const model::Actor* unpressable_button_screen(const model::Document& doc) {
    constexpr FieldId kUiAsset{21};
    static const CsNameHash canvas_system = system_of_type("CCanvasUICRWin10");
    std::vector<u64> with_buttons;
    for (const model::CanvasFieldEdit& e : doc.canvas_edits)
        if (e.path == kCanvasAddPath && adds_button(e.value)) with_buttons.push_back(e.asset);
    if (with_buttons.empty()) return nullptr;
    std::sort(with_buttons.begin(), with_buttons.end());
    for (const model::Actor& actor : doc.actors) {
        if (actor_takes_button_presses(actor)) continue;
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != canvas_system) continue;
            for (const auto& [field, value] : c.fields) {
                if (field != kUiAsset) continue;
                u64 shown = 0;
                if (const u64* v = std::get_if<u64>(&value.v)) shown = *v;
                else if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) shown = static_cast<u64>(*s);
                if (std::binary_search(with_buttons.begin(), with_buttons.end(), shown)) return &actor;
            }
        }
    }
    return nullptr;
}

}  // namespace echo::codecs
