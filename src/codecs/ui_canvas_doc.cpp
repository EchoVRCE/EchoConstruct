// The frozen U0a contract (decode_canvas / set_field / encode_canvas) and the behaviour vocabulary, layered on the
// structural codec in ui_canvas.cpp.
#include <echo/codecs/ui_canvas.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace echo::codecs {

namespace {

// rad_hash(name) == hash on every row; ui_canvas_roundtrip_tests re-derives each one.
constexpr std::pair<u64, std::string_view> kBehaviourTypes[] = {
    {0x049959F49B4BE296ull, "R15ElementAnimationBehavior"},
    {0x065C9890A054731Cull, "R15BattlePassIconBehavior"},
    {0x15E7201B96C898CCull, "R15PointerInteractScrollableButtonBehavior"},
    {0x175CD964B7620B3Aull, "R15StoreItemBehavior"},
    {0x18A81356FCDF2426ull, "R15SpriteBlinkBehavior"},
    {0x1EF704DC4D722522ull, "R15BattlePassScrollableElementBehavior"},
    {0x23AA648EEAE317C6ull, "ScrollablePageBehavior"},
    {0x254E261D473033C6ull, "R15PointerCursorBehavior"},
    {0x25A150F2E033E684ull, "TextAnchorBehavior"},
    {0x26CC5A370DD11758ull, "TwoStatePositionBehavior"},
    {0x271537A8F2E29802ull, "R15ItemPreviewBehavior"},
    {0x2EFB3F636D1C8E32ull, "R15TextEntryBehavior"},
    {0x3DB10F45E4912AF2ull, "R15SelectedFrameBehavior"},
    {0x521BC196AC8D967Cull, "R15CustomizationEquippedHighlightBehavior"},
    {0x53BFBDE599FCC232ull, "FlipbookBehavior"},
    {0x54384993F5A47462ull, "R15PointerInteractBehavior"},
    {0x54C7726BF54AA61Aull, "R15CustomizationTitlePreviewBehavior"},
    {0x5BE7348FADD9CE8Cull, "RadioButtonBehavior"},
    {0x6E92421E78ACFF4Cull, "R15StoreScrollablePageBehavior"},
    {0x84334C58BB9DA1C4ull, "R15CustomizationItemTypeNotificationBehavior"},
    {0x89C6311478B8A9EEull, "R15CustomizationScrollablePageBehavior"},
    {0x89DBB7C4B48FD526ull, "R15PointerInteractStateControlBehavior"},
    {0x8DE7DA8C1710DB16ull, "R15BattlePassTierProgressBarBehavior"},
    {0x94916DC51980AE54ull, "TextResizeBehavior"},
    {0x983602E4A8DFE69Cull, "ScrollableElementBehavior"},
    {0xA53ED8A321CB9320ull, "R15CustomizationItemLockBehavior"},
    {0xAAC3C4FD643FF5B0ull, "R15CustomizationScrollableElementBehavior"},
    {0xD50027525038EC0Aull, "R15DynLoadTextureBehavior"},
    {0xE468F64B9BE9C5AEull, "R15PointerInteractScrollableDisableBehavior"},
    {0xEA3A141D50DAEDE8ull, "R15CustomizationSFXProgressBehavior"},
    {0xF584CAAF62798CD2ull, "ScrollableListBehavior"},
    {0xF7DCD55B1A52B58Cull, "R15ItemRarityFrameBehavior"},
};

constexpr std::size_t kHdr = 432, kPrim = 224, kInfo = 88;

template <class T>
T rd(std::span<const u8> b, std::size_t at) {
    T v{};
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

Status refuse(std::string code, std::string message, std::string subject) {
    Status s;
    s.add(Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt});
    return s;
}

// The element is the subject by its symbol, so a reader matches it without parsing the subject text.
Status refuse_element(std::string code, std::string message, std::string subject, u64 element) {
    Diagnostic d{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt};
    d.subject_id = element;
    d.subject_kind = foundation::IdKind::Element;
    Status s;
    s.add(std::move(d));
    return s;
}

template <class T>
Result<T> fail_with(std::span<const Diagnostic> diags) {
    return Result<T>(std::vector<Diagnostic>(diags.begin(), diags.end()));
}

template <class T>
Result<T> fail_with(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{
        Diagnostic{Severity::Blocking, std::move(code), std::move(message), "CUICanvasResourceWin10", std::nullopt}});
}

CanvasFieldKind kind_of(std::string_view field, u32 type) {
    if (field == "rect" || field == "uv") return CanvasFieldKind::Rect;
    if (field == "rgba" || field == "shadow_rgba") return CanvasFieldKind::Color;
    if (field == "name") return CanvasFieldKind::Symbol;
    if (field == "resource") {
        if (type == static_cast<u32>(UiPrimType::Sprite)) return CanvasFieldKind::ImageRef;
        if (type == static_cast<u32>(UiPrimType::Text)) return CanvasFieldKind::FontRef;
        return CanvasFieldKind::Symbol;
    }
    if (field == "size" || field == "align" || field == "line_height") return CanvasFieldKind::Float;
    return CanvasFieldKind::Int;
}

// Fields a caller may not edit: the type changes which ranges are named, and the index, slot and capacity are
// the framing the walk itself depends on.
bool structural(std::string_view field) {
    return field == "type" || field == "index" || field == "text_slot" || field == "text_capacity";
}

std::size_t align_up(std::size_t at, std::size_t a) { return (at + a - 1) / a * a; }

std::size_t utf8_codepoints(std::span<const u8> bytes) {
    return static_cast<std::size_t>(std::count_if(bytes.begin(), bytes.end(), [](u8 b) { return (b & 0xC0) != 0x80; }));
}

}  // namespace

std::string_view ui_behaviour_type_name(u64 type) noexcept {
    for (const auto& [hash, name] : kBehaviourTypes)
        if (hash == type) return name;
    return {};
}

std::span<const std::pair<u64, std::string_view>> ui_behaviour_types() noexcept { return kBehaviourTypes; }

bool ui_payload_table(std::span<const u8> p, UiPayloadTable& out) noexcept {
    if (p.size() < 64 || rd<u64>(p, 8) != 0) return false;
    const u64 bytes = rd<u64>(p, 16), capacity = rd<u64>(p, 48), count = rd<u64>(p, 56);
    if (count == 0 || capacity != count || bytes % count != 0 || 64 + bytes != p.size()) return false;
    out = {static_cast<u32>(bytes / count), static_cast<u32>(count)};
    return true;
}

std::string canvas_element_name(u64 name_sym) { return foundation::key_spelling(foundation::HexKey(name_sym, foundation::k0xHex16)); }

std::string canvas_element_shown(std::string_view element) {
    if (const std::optional<u64> sym = foundation::parse_hex(element, foundation::k0xHex16)) return foundation::id_name(*sym, foundation::IdKind::Element);
    return std::string(element);
}

Result<CanvasDoc> decode_canvas(std::span<const u8> file) {
    Result<UiCanvas> decoded = decode_ui_canvas(file);
    if (!decoded.ok()) return fail_with<CanvasDoc>(decoded.diagnostics());
    const UiCanvas& c = decoded.value();
    if (encode_ui_canvas(c) != std::vector<u8>(file.begin(), file.end())) {
        return fail_with<CanvasDoc>("FMT.UICANVAS.ROUNDTRIP", "the canvas does not re-encode byte for byte");
    }
    CanvasDoc doc;
    doc.px_w = c.width;
    doc.px_h = c.height;
    doc.framing_proven = c.status == UiDecodeStatus::Honest;
    doc.bytes.assign(file.begin(), file.end());

    // The same packing encode_ui_canvas uses; a text prim's pool offset is relative to the pool table.
    std::size_t at = kHdr + c.prims.size() * kPrim;
    std::size_t info_at = at;
    if (!c.behaviours.empty()) {
        info_at = at = align_up(at, 8);
        at += c.behaviours.size() * kInfo;
        for (const UiBehaviour& b : c.behaviours) at += b.payload.size();
    }
    if (!c.sprite_rects.empty()) at = align_up(at, 8) + c.sprite_rects.size() * 24;
    if (!c.u32s.empty()) at = align_up(at, 4) + c.u32s.size() * 4;
    const std::size_t pool_at = at;

    for (std::size_t i = 0; i < c.prims.size(); ++i) {
        const UiPrimitive& p = c.prims[i];
        CanvasElement e{canvas_element_name(p.name), p.name, p.type, {}};
        const u32 base = static_cast<u32>(kHdr + i * kPrim);
        for (const FieldRange& f : ui_primitive_fields()) {
            if (!field_applies(f, p.type) || structural(f.name)) continue;
            e.fields.push_back({std::string(f.name), kind_of(f.name, p.type), base + f.offset, f.width});
        }
        if (p.type == static_cast<u32>(UiPrimType::Text) && p.text_slot < c.u32s.size() && p.text_capacity != 0) {
            e.fields.push_back({"text", CanvasFieldKind::Text, static_cast<u32>(pool_at + c.u32s[p.text_slot]), p.text_capacity});
        }
        e.fields.push_back({"offsets", CanvasFieldKind::Rect, base + 52, 16});
        e.fields.push_back({"position", CanvasFieldKind::Float, base + 76, 8});
        doc.elements.push_back(std::move(e));
    }
    for (std::size_t k = 0; k < c.behaviours.size(); ++k) {
        const UiBehaviour& b = c.behaviours[k];
        if (b.prim >= doc.elements.size()) continue;
        const u32 info = static_cast<u32>(info_at + k * kInfo);
        const std::string tag = "behaviour[" + std::to_string(k) + "].";
        doc.elements[b.prim].fields.push_back({tag + "type", CanvasFieldKind::Symbol, info, 8});
        doc.elements[b.prim].fields.push_back({tag + "name", CanvasFieldKind::Symbol, info + 8, 8});
    }
    return Result<CanvasDoc>(std::move(doc));
}

Status set_field(CanvasDoc& doc, u64 element, std::string_view path, const model::FieldValue& value) {
    const auto named = [&](const CanvasElement& x) { return x.name_sym == element; };
    const auto e = std::find_if(doc.elements.begin(), doc.elements.end(), named);
    if (e == doc.elements.end()) return refuse_element("CANVAS.NO_ELEMENT", "no element named " + canvas_element_shown(element), {}, element);
    if (std::count_if(doc.elements.begin(), doc.elements.end(), named) > 1) {
        return refuse_element("CANVAS.DUPLICATE_ELEMENT", "Two elements of this stock screen are both named " + canvas_element_shown(element)
                                                              + ", so the editor cannot tell which one to change.", e->name, element);
    }
    const auto shown = [element] { return canvas_element_shown(element); };   // only for a message: a new element's name is no game name, and each try is logged
    const auto f = std::find_if(e->fields.begin(), e->fields.end(), [&](const CanvasField& x) { return x.path == path; });
    if (f == e->fields.end()) {
        return refuse_element("CANVAS.NOT_PROVEN", "element " + shown() + " has no proven field " + std::string(path), e->name, element);
    }
    if (std::size_t{f->offset} + f->width > doc.bytes.size()) {
        return refuse_element("CANVAS.RANGE", "field " + f->path + " of " + shown() + " runs past the file", e->name, element);
    }
    std::vector<u8> raw;
    std::visit([&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::vector<u8>>) {
            raw = v;
        } else if constexpr (std::is_same_v<T, Quat>) {
            const f32 q[4] = {v.x, v.y, v.z, v.w};
            raw.assign(reinterpret_cast<const u8*>(q), reinterpret_cast<const u8*>(q) + sizeof q);
        } else if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, i32> || std::is_same_v<T, f32> || std::is_same_v<T, u64>
                             || std::is_same_v<T, Symbol64>) {
            raw.assign(reinterpret_cast<const u8*>(&v), reinterpret_cast<const u8*>(&v) + sizeof v);
        }
    }, value.v);
    u8* dst = doc.bytes.data() + f->offset;
    if (f->kind == CanvasFieldKind::Text) {
        Status status;
        // The game ends a text at its first NUL, so one inside it (a JSON escape from an agent) would hide the rest.
        if (std::find(raw.begin(), raw.end(), u8{0}) != raw.end()) {
            if (perf::mutant("canvas_text_nul_refuse")) {
                return refuse("CANVAS.TEXT_NUL", "the text for " + shown() + " contains a NUL byte", e->name);
            }
            std::erase(raw, u8{0});
            status.add(Diagnostic{Severity::Info, "CANVAS.TEXT_NUL_DROPPED",
                                  "The text for " + shown() + " held invisible NUL characters. They were dropped, because the "
                                  "game stops reading a text at the first one.",
                                  e->name, {}});
        }
        if (raw.size() >= f->width) {
            const std::size_t typed = utf8_codepoints(raw);
            std::size_t keep = f->width - 1;
            while (keep > 0 && (raw[keep] & 0xC0) == 0x80) --keep;   // never split a UTF-8 character
            raw.resize(keep);
            status.add(Diagnostic{Severity::Info, "CANVAS.TEXT_TOO_LONG",
                                  "The text for " + shown() + " was cut to the " + std::to_string(utf8_codepoints(raw)) + " of its "
                                      + std::to_string(typed) + " characters that fit this element.",
                                  e->name, {}});
        }
        std::memset(dst, 0, f->width);
        if (!raw.empty()) std::memcpy(dst, raw.data(), raw.size());
        return status;
    }
    if (raw.size() != f->width) {
        return refuse("CANVAS.WIDTH", "field " + f->path + " of " + shown() + " is " + std::to_string(f->width) + " B; the value is "
                                          + std::to_string(raw.size()) + " B", e->name);
    }
    std::memcpy(dst, raw.data(), raw.size());
    return {};
}

Result<std::vector<u8>> encode_canvas(const CanvasDoc& doc) {
    Result<UiCanvas> decoded = decode_ui_canvas(doc.bytes);
    if (!decoded.ok()) return fail_with<std::vector<u8>>(decoded.diagnostics());
    std::vector<u8> out = encode_ui_canvas(decoded.value());
    if (out != doc.bytes) {
        std::size_t i = 0;
        while (i < out.size() && i < doc.bytes.size() && out[i] == doc.bytes[i]) ++i;
        return fail_with<std::vector<u8>>("FMT.UICANVAS.ENCODE", "the canvas re-encodes differently from +" + std::to_string(i));
    }
    return Result<std::vector<u8>>(std::move(out));
}

}  // namespace echo::codecs
