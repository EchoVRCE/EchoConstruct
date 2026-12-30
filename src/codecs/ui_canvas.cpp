#include <echo/codecs/ui_canvas.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>

namespace echo::codecs {

namespace {

constexpr std::size_t kHeaderBytes = 432;
constexpr std::size_t kPrimBytes = 224;
constexpr std::size_t kInfoBytes = 88;
constexpr std::size_t kQuadEntryBytes = 24;
constexpr std::size_t kPairEntryBytes = 24;

struct TableSpec {
    const char* name;
    u32         desc;
    u32         stride;
    u32         align;
};
constexpr TableSpec kPrims{"prim", 80, kPrimBytes, 8};
constexpr TableSpec kBehaviours{"behaviour", 136, kInfoBytes, 8};
constexpr TableSpec kSpriteRects{"sprite rect", 192, kQuadEntryBytes, 8};
constexpr TableSpec kTextOffsets{"text offset", 256, 4, 4};
constexpr TableSpec kPool{"string pool", 312, 1, 1};
constexpr TableSpec kPairMap{"pair map", 368, kPairEntryBytes, 8};
constexpr TableSpec kTables[] = {kPrims, kBehaviours, kSpriteRects, kTextOffsets, kPool, kPairMap};
constexpr TableSpec kTailTables[] = {kSpriteRects, kTextOffsets, kPool, kPairMap};

constexpr u32 kDescBytesAt = 8, kDescCapacityAt = 40, kDescCountAt = 48;
constexpr u32 kHeaderTagAt = 0, kHeaderWidthAt = 12, kHeaderHeightAt = 16;
constexpr u32 kInfoTypeAt = 0, kInfoNameAt = 8, kInfoPayloadDesc = 16, kInfoPrimAt = 72;
constexpr u64 kMaxCapacity = u64{1} << 32;

constexpr u16 type_bit(UiPrimType t) { return static_cast<u16>(1u << static_cast<u32>(t)); }
constexpr u16 kColourTypes = type_bit(UiPrimType::Text) | type_bit(UiPrimType::Group) | type_bit(UiPrimType::Sprite)
                             | type_bit(UiPrimType::ChildCanvas) | (1u << 6);
constexpr u16 kResourceTypes = type_bit(UiPrimType::Text) | type_bit(UiPrimType::Group) | type_bit(UiPrimType::Sprite)
                               | type_bit(UiPrimType::ChildCanvas);
constexpr u16 kSprite = type_bit(UiPrimType::Sprite);
constexpr u16 kText = type_bit(UiPrimType::Text);

#define ECHO_UI_FIELD(field, off, types) \
    FieldRange { #field, off, static_cast<u16>(sizeof(UiPrimitive::field)), static_cast<u16>(offsetof(UiPrimitive, field)), types }
constexpr FieldRange kFields[] = {
    ECHO_UI_FIELD(name, 0, kAllPrimTypes),        ECHO_UI_FIELD(type, 8, kAllPrimTypes),
    ECHO_UI_FIELD(rect, 20, kAllPrimTypes),       ECHO_UI_FIELD(size, 84, kAllPrimTypes),
    ECHO_UI_FIELD(parent, 92, kAllPrimTypes),     ECHO_UI_FIELD(index, 96, kAllPrimTypes),
    ECHO_UI_FIELD(rgba, 120, kColourTypes),       ECHO_UI_FIELD(resource, 136, kResourceTypes),
    ECHO_UI_FIELD(uv, 144, kSprite),              ECHO_UI_FIELD(text_slot, 144, kText),
    ECHO_UI_FIELD(text_capacity, 148, kText),     ECHO_UI_FIELD(align, 156, kText),
    ECHO_UI_FIELD(font_size, 164, kText),         ECHO_UI_FIELD(shadow_rgba, 176, kText),
    ECHO_UI_FIELD(line_height, 196, kText),
};
#undef ECHO_UI_FIELD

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

std::size_t align_up(std::size_t at, std::size_t align) { return (at + align - 1) / align * align; }

struct Range {
    std::size_t at{}, count{};
};

struct Layout {
    UiDecodeStatus     status{UiDecodeStatus::Honest};
    std::string        code;     // Failed only
    std::string        reason;
    Range              prims, infos;
    std::vector<Range> payloads;
    Range              tails[4];  // kTailTables order
    bool               tails_located{};
    std::size_t        padding{};
    std::size_t        located_end{};   // bytes the walk accounts for, from 0
};

bool all_zero(std::span<const u8> bytes, std::size_t from, std::size_t to) {
    for (std::size_t i = from; i < to; ++i)
        if (bytes[i] != 0) return false;
    return true;
}

Layout locate(std::span<const u8> bytes) {
    Layout out;
    auto fail = [&](const char* code, std::string reason) {
        out.status = UiDecodeStatus::Failed;
        out.code = code;
        out.reason = std::move(reason);
        return out;
    };
    if (bytes.size() < kHeaderBytes) {
        return fail("FMT.UICANVAS.SHORT", std::to_string(bytes.size()) + " bytes, shorter than the 432-B header");
    }
    u64 counts[6]{};
    for (std::size_t t = 0; t < 6; ++t) {
        const TableSpec& spec = kTables[t];
        const u64 data = load<u64>(bytes, spec.desc);
        const u64 size = load<u64>(bytes, spec.desc + kDescBytesAt);
        const u64 capacity = load<u64>(bytes, spec.desc + kDescCapacityAt);
        counts[t] = load<u64>(bytes, spec.desc + kDescCountAt);
        if (data != 0 || capacity > kMaxCapacity || counts[t] > capacity || size != capacity * spec.stride) {
            return fail("FMT.UICANVAS.TABLE", std::string("the ") + spec.name + " table descriptor at +" + std::to_string(spec.desc)
                                                  + " is not a resting table (count " + std::to_string(counts[t])
                                                  + ", capacity " + std::to_string(capacity) + ")");
        }
    }
    const u64 prim_count = counts[0], info_count = counts[1];
    std::size_t at = kHeaderBytes;
    if (prim_count > (bytes.size() - at) / kPrimBytes) {
        return fail("FMT.UICANVAS.PRIMS", std::to_string(prim_count) + " prims overrun the file");
    }
    out.prims = {at, static_cast<std::size_t>(prim_count)};
    at += out.prims.count * kPrimBytes;

    auto pad_to = [&](std::size_t align) {
        const std::size_t to = align_up(at, align);
        if (to > bytes.size()) return false;
        if (!all_zero(bytes, at, to) && out.status == UiDecodeStatus::Honest) {
            out.status = UiDecodeStatus::Unsupported;
            out.reason = "nonzero padding at +" + std::to_string(at);
        }
        out.padding += to - at;
        at = to;
        return true;
    };
    auto stop = [&](std::string reason) {
        out.status = UiDecodeStatus::Unsupported;
        out.reason = std::move(reason);
        out.located_end = at;
        return out;
    };

    if (info_count != 0) {
        if (!pad_to(kBehaviours.align) || info_count > (bytes.size() - at) / kInfoBytes) {
            return stop(std::to_string(info_count) + " behaviour infos overrun the file");
        }
        out.infos = {at, static_cast<std::size_t>(info_count)};
        at += out.infos.count * kInfoBytes;
        for (std::size_t i = 0; i < out.infos.count; ++i) {
            const std::size_t desc = out.infos.at + i * kInfoBytes + kInfoPayloadDesc;
            const u64 size = load<u64>(bytes, desc + kDescBytesAt);
            const u64 count = load<u64>(bytes, desc + kDescCountAt);
            if (load<u64>(bytes, desc) != 0 || size != count || load<u64>(bytes, desc + kDescCapacityAt) != count) {
                return stop("behaviour " + std::to_string(i) + "'s payload descriptor is not a resting byte table");
            }
            if (count > bytes.size() - at) {   // payloads pack back to back: 2 stock files carry odd sizes
                return stop("behaviour " + std::to_string(i) + "'s " + std::to_string(count) + "-B payload overruns the file");
            }
            out.payloads.push_back({at, static_cast<std::size_t>(count)});
            at += static_cast<std::size_t>(count);
        }
    }

    for (std::size_t t = 0; t < 4; ++t) {
        const TableSpec& spec = kTailTables[t];
        const u64 count = counts[2 + t];
        if (count == 0) {
            out.tails[t] = {at, 0};
            continue;
        }
        if (!pad_to(spec.align) || count > (bytes.size() - at) / spec.stride) {
            if (info_count == 0) {
                return fail("FMT.UICANVAS.TABLES", std::string("the ") + spec.name + " table (" + std::to_string(count)
                                                       + " entries at +" + std::to_string(at) + ") overruns the file");
            }
            return stop(std::string("after the behaviour block, the ") + spec.name + " table overruns the file");
        }
        out.tails[t] = {at, static_cast<std::size_t>(count)};
        at += out.tails[t].count * spec.stride;
    }
    out.tails_located = true;
    out.located_end = at;
    if (at != bytes.size() && out.status == UiDecodeStatus::Honest) {
        out.status = UiDecodeStatus::Unsupported;
        out.reason = std::to_string(bytes.size() - at) + " bytes after the tables are unlocated";
    }
    return out;
}

bool valid_text(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const u8 c = static_cast<u8>(s[i]);
        if (c < 0x80) {
            if ((c < 0x20 && c != '\n') || c == 0x7F) return false;   // LF is authored (24 stock strings break lines)
            ++i;
            continue;
        }
        const std::size_t extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : 0;
        if (extra == 0 || c > 0xF4 || i + extra >= s.size()) return false;
        u32 cp = c & (0x3Fu >> extra);
        for (std::size_t k = 1; k <= extra; ++k) {
            const u8 cc = static_cast<u8>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if ((extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

bool well_formed_symbol(u64 s) { return s != 0 && s != ~u64{0}; }

UiPrimitive decode_prim(std::span<const u8> raw) {
    UiPrimitive p;
    std::memcpy(p.unnamed.data(), raw.data(), kPrimBytes);
    const u32 type = load<u32>(raw, 8);
    for (const FieldRange& f : kFields) {
        if (!field_applies(f, type)) continue;
        std::memcpy(reinterpret_cast<u8*>(&p) + f.member, raw.data() + f.offset, f.width);
        std::memset(p.unnamed.data() + f.offset, 0, f.width);
    }
    return p;
}

void encode_prim(const UiPrimitive& p, std::span<u8> out) {
    std::memcpy(out.data(), p.unnamed.data(), kPrimBytes);
    for (const FieldRange& f : kFields) {
        if (field_applies(f, p.type)) std::memcpy(out.data() + f.offset, reinterpret_cast<const u8*>(&p) + f.member, f.width);
    }
}

std::string first_content_problem(const UiCanvas& c) {
    const std::size_t n = c.prims.size();
    for (std::size_t i = 0; i < n; ++i) {
        const UiPrimitive& p = c.prims[i];
        const std::string at = "prim " + std::to_string(i);
        if (p.index != static_cast<i32>(i)) return at + " carries index " + std::to_string(p.index);
        if (p.parent < -1 || p.parent >= static_cast<i32>(n) || p.parent == static_cast<i32>(i)) {
            return at + "'s parent " + std::to_string(p.parent) + " is not a prim";
        }
        switch (static_cast<UiPrimType>(p.type)) {
        case UiPrimType::Text: {
            if (p.text_slot >= c.u32s.size()) return at + "'s text slot " + std::to_string(p.text_slot) + " is past the offset table";
            const u64 begin = c.u32s[p.text_slot];
            if (begin + p.text_capacity > c.pool.size()) return at + "'s text runs past the string pool";
            if (!valid_text(text_of(c, p))) return at + "'s text is not UTF-8 without control bytes";
            break;
        }
        case UiPrimType::Sprite:
            if (!well_formed_symbol(p.resource)) return at + " is a sprite without a texture symbol";
            break;
        case UiPrimType::ChildCanvas:
            if (p.resource == ~u64{0}) return at + "'s child canvas symbol is malformed";
            break;
        default: break;
        }
    }
    // One offset per text prim, each slot read once [277/277 stock files]; a shifted tail fails this.
    std::vector<u8> slot_used(c.u32s.size(), 0);
    for (const UiPrimitive& p : c.prims) {
        if (p.type == static_cast<u32>(UiPrimType::Text) && slot_used[p.text_slot]++ != 0) {
            return "text slot " + std::to_string(p.text_slot) + " is read by two prims";
        }
    }
    for (std::size_t s = 0; s < slot_used.size(); ++s)
        if (slot_used[s] == 0) return "text offset " + std::to_string(s) + " belongs to no text prim";
    for (std::size_t i = 0; i < c.behaviours.size(); ++i) {
        if (c.behaviours[i].prim >= n) return "behaviour " + std::to_string(i) + " drives prim " + std::to_string(c.behaviours[i].prim);
    }
    return {};
}

void zero(std::array<u8, 432>& header, std::size_t at, std::size_t width) { std::memset(header.data() + at, 0, width); }

}  // namespace

std::span<const FieldRange> ui_primitive_fields() noexcept { return kFields; }

std::array<f32, 2> ui_canvas_authored_size(const UiCanvas& c) noexcept {
    const u32 w = load<u32>(c.header_unnamed, 20), h = load<u32>(c.header_unnamed, 24);
    if (w == 0 || h == 0) return {static_cast<f32>(c.width), static_cast<f32>(c.height)};
    return {static_cast<f32>(w), static_cast<f32>(h)};
}

std::vector<std::array<f32, 4>> ui_canvas_layout(const UiCanvas& c) {
    const std::size_t n = c.prims.size();
    std::vector<std::array<f32, 4>> rects(n);
    std::vector<u8> state(n, 0);   // 0 unresolved, 1 resolving, 2 resolved
    const std::array<f32, 2> authored = ui_canvas_authored_size(c);
    auto resolve = [&](auto&& self, std::size_t i) -> void {
        if (state[i] == 2) return;
        state[i] = 1;
        const UiPrimitive& p = c.prims[i];
        std::array<f32, 4> parent{0.f, 0.f, authored[0], authored[1]};
        const std::size_t up = static_cast<std::size_t>(static_cast<u32>(p.parent));
        if (up < n && state[up] != 1) {
            self(self, up);
            parent = rects[up];
        }
        const f32 w = parent[2] - parent[0], h = parent[3] - parent[1];
        for (std::size_t k = 0; k < 4; ++k) {
            const f32 anchor = load<f32>(p.unnamed, 36 + 4 * k), offset = load<f32>(p.unnamed, 52 + 4 * k);
            rects[i][k] = parent[k % 2] + (k % 2 == 0 ? w : h) * anchor + offset;
        }
        state[i] = 2;
    };
    for (std::size_t i = 0; i < n; ++i) resolve(resolve, i);
    return rects;
}

bool field_applies(const FieldRange& f, u32 prim_type) noexcept {
    return f.types == kAllPrimTypes || (prim_type < 16 && ((f.types >> prim_type) & 1u) != 0);
}

std::string_view text_of(const UiCanvas& c, const UiPrimitive& p) {
    if (p.type != static_cast<u32>(UiPrimType::Text) || p.text_slot >= c.u32s.size()) return {};
    const std::size_t begin = c.u32s[p.text_slot];
    if (begin >= c.pool.size()) return {};
    std::string_view s(c.pool.data() + begin, std::min<std::size_t>(p.text_capacity, c.pool.size() - begin));
    return s.substr(0, s.find('\0'));
}

Result<UiCanvas> decode_ui_canvas(std::span<const u8> bytes) {
    const Layout layout = locate(bytes);
    if (layout.status == UiDecodeStatus::Failed) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = layout.code;
        d.message = layout.reason;
        d.subject = "CUICanvasResourceWin10";
        return Result<UiCanvas>(std::vector<Diagnostic>{std::move(d)});
    }
    UiCanvas c;
    std::memcpy(c.header_unnamed.data(), bytes.data(), kHeaderBytes);
    c.header_tag = load<u64>(bytes, kHeaderTagAt);
    c.width = load<u32>(bytes, kHeaderWidthAt);
    c.height = load<u32>(bytes, kHeaderHeightAt);
    zero(c.header_unnamed, kHeaderTagAt, 8);
    zero(c.header_unnamed, kHeaderWidthAt, 4);
    zero(c.header_unnamed, kHeaderHeightAt, 4);
    for (const TableSpec& t : kTables) zero(c.header_unnamed, t.desc + kDescCountAt, 8);

    c.prims.reserve(layout.prims.count);
    for (std::size_t i = 0; i < layout.prims.count; ++i) {
        c.prims.push_back(decode_prim(bytes.subspan(layout.prims.at + i * kPrimBytes, kPrimBytes)));
    }
    for (std::size_t i = 0; i < layout.payloads.size(); ++i) {
        const std::size_t info = layout.infos.at + i * kInfoBytes;
        UiBehaviour b;
        std::memcpy(b.unnamed.data(), bytes.data() + info, kInfoBytes);
        b.type = load<u64>(bytes, info + kInfoTypeAt);
        b.name = load<u64>(bytes, info + kInfoNameAt);
        b.prim = load<u32>(bytes, info + kInfoPrimAt);
        for (u32 at : {kInfoTypeAt, kInfoNameAt, kInfoPayloadDesc + kDescBytesAt, kInfoPayloadDesc + kDescCapacityAt,
                       kInfoPayloadDesc + kDescCountAt}) {
            std::memset(b.unnamed.data() + at, 0, 8);
        }
        std::memset(b.unnamed.data() + kInfoPrimAt, 0, 4);
        const Range& payload = layout.payloads[i];
        b.payload.assign(bytes.begin() + payload.at, bytes.begin() + payload.at + payload.count);
        c.behaviours.push_back(std::move(b));
    }
    if (layout.tails_located) {
        const Range& quads = layout.tails[0];
        c.sprite_rects.resize(quads.count);
        for (std::size_t i = 0; i < quads.count; ++i) {
            const std::size_t at = quads.at + i * kQuadEntryBytes;
            c.sprite_rects[i].first = load<u64>(bytes, at);
            std::memcpy(c.sprite_rects[i].second.data(), bytes.data() + at + 8, 16);
        }
        c.u32s.resize(layout.tails[1].count);
        if (!c.u32s.empty()) std::memcpy(c.u32s.data(), bytes.data() + layout.tails[1].at, c.u32s.size() * 4);
        c.pool.assign(reinterpret_cast<const char*>(bytes.data() + layout.tails[2].at), layout.tails[2].count);
        c.pair_map.resize(layout.tails[3].count);
        if (!c.pair_map.empty()) std::memcpy(c.pair_map.data(), bytes.data() + layout.tails[3].at, c.pair_map.size() * kPairEntryBytes);
    }
    c.status = layout.status;
    c.status_reason = layout.reason;
    if (c.status == UiDecodeStatus::Honest) {
        c.status_reason = first_content_problem(c);
        if (!c.status_reason.empty()) c.status = UiDecodeStatus::Unsupported;
    }
    return Result<UiCanvas>(std::move(c));
}

std::vector<u8> encode_ui_canvas(const UiCanvas& c) {
    const u64 counts[6] = {c.prims.size(), c.behaviours.size(), c.sprite_rects.size(), c.u32s.size(), c.pool.size(), c.pair_map.size()};
    std::size_t at = kHeaderBytes + c.prims.size() * kPrimBytes;
    std::size_t info_at = 0;
    std::vector<std::size_t> payload_at;
    if (!c.behaviours.empty()) {
        info_at = at = align_up(at, kBehaviours.align);
        at += c.behaviours.size() * kInfoBytes;
        for (const UiBehaviour& b : c.behaviours) {
            payload_at.push_back(at);
            at += b.payload.size();
        }
    }
    std::size_t tail_at[4]{};
    for (std::size_t t = 0; t < 4; ++t) {
        if (counts[2 + t] != 0) at = align_up(at, kTailTables[t].align);
        tail_at[t] = at;
        at += counts[2 + t] * kTailTables[t].stride;
    }

    std::vector<u8> out(at, 0);
    const std::span<u8> o(out);
    std::memcpy(out.data(), c.header_unnamed.data(), kHeaderBytes);
    store(o, kHeaderTagAt, c.header_tag);
    store(o, kHeaderWidthAt, c.width);
    store(o, kHeaderHeightAt, c.height);
    for (std::size_t t = 0; t < 6; ++t) {
        const TableSpec& spec = kTables[t];
        store(o, spec.desc + kDescCountAt, counts[t]);
        if (load<u64>(o, spec.desc + kDescCapacityAt) < counts[t]) {
            store(o, spec.desc + kDescCapacityAt, counts[t]);
            store(o, spec.desc + kDescBytesAt, counts[t] * spec.stride);
        }
    }
    for (std::size_t i = 0; i < c.prims.size(); ++i) encode_prim(c.prims[i], o.subspan(kHeaderBytes + i * kPrimBytes, kPrimBytes));
    for (std::size_t i = 0; i < c.behaviours.size(); ++i) {
        const UiBehaviour& b = c.behaviours[i];
        const std::size_t info = info_at + i * kInfoBytes;
        const u64 payload_size = b.payload.size();
        std::memcpy(out.data() + info, b.unnamed.data(), kInfoBytes);
        store(o, info + kInfoTypeAt, b.type);
        store(o, info + kInfoNameAt, b.name);
        store(o, info + kInfoPayloadDesc + kDescBytesAt, payload_size);
        store(o, info + kInfoPayloadDesc + kDescCapacityAt, payload_size);
        store(o, info + kInfoPayloadDesc + kDescCountAt, payload_size);
        store(o, info + kInfoPrimAt, b.prim);
        if (!b.payload.empty()) std::memcpy(out.data() + payload_at[i], b.payload.data(), b.payload.size());
    }
    for (std::size_t i = 0; i < c.sprite_rects.size(); ++i) {
        store(o, tail_at[0] + i * kQuadEntryBytes, c.sprite_rects[i].first);
        std::memcpy(out.data() + tail_at[0] + i * kQuadEntryBytes + 8, c.sprite_rects[i].second.data(), 16);
    }
    if (!c.u32s.empty()) std::memcpy(out.data() + tail_at[1], c.u32s.data(), c.u32s.size() * 4);
    if (!c.pool.empty()) std::memcpy(out.data() + tail_at[2], c.pool.data(), c.pool.size());
    if (!c.pair_map.empty()) std::memcpy(out.data() + tail_at[3], c.pair_map.data(), c.pair_map.size() * kPairEntryBytes);
    return out;
}

UiCanvasClosure closure_of(std::span<const u8> bytes) {
    UiCanvasClosure out{bytes.size(), 0, 0, 0};
    const Layout layout = locate(bytes);
    if (layout.status == UiDecodeStatus::Failed) {
        out.unlocated = bytes.size();
        return out;
    }
    out.named = 8 + 4 + 4 + 6 * 8;
    out.located_unnamed = kHeaderBytes - out.named + layout.padding;
    for (std::size_t i = 0; i < layout.prims.count; ++i) {
        const u32 type = load<u32>(bytes, layout.prims.at + i * kPrimBytes + 8);
        u64 named = 0;
        for (const FieldRange& f : kFields)
            if (field_applies(f, type)) named += f.width;
        out.named += named;
        out.located_unnamed += kPrimBytes - named;
    }
    constexpr u64 kInfoNamed = 8 + 8 + 3 * 8 + 4;
    out.named += layout.payloads.size() * kInfoNamed;
    out.located_unnamed += layout.payloads.size() * (kInfoBytes - kInfoNamed);
    for (const Range& p : layout.payloads) out.located_unnamed += p.count;
    if (layout.tails_located) {
        for (std::size_t t = 0; t < 4; ++t) out.named += layout.tails[t].count * kTailTables[t].stride;
    }
    out.unlocated = bytes.size() - out.named - out.located_unnamed;
    return out;
}

}  // namespace echo::codecs
