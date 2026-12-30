#pragma once

// CUICanvasResourceWin10: a UI canvas (SUICanvasData). A 432-B header holds six table descriptors, which
// SUICanvasData::Inspect walks in this order; the tables follow the header, packed in the
// same order, each starting at its element alignment:
//   +80  CTable<SUI2Primitive>                    224 B     prims
//   +136 CTableXT<SUIBehaviorInfo>                88 B      each info sizes its payload; payloads follow, unpadded
//   +192 CMap<CSymbol64, CQuad>                   24 B      named sprite rects
//   +256 CTable<u32>                              4 B       one pool offset per text prim (its "slot")
//   +312 CTable<char>                             1 B       the string pool
//   +368 CMap<CSymbol64, CPair<CSymbol64, ...>>   24 B
// A descriptor is 56 B (a CMap's 64 B): data pointer +0 (0 at rest), byte size +8 = capacity * stride,
// capacity +40, count +48. This forward walk closes all 277 stock files byte-exactly, the 90 with a
// behaviour block included, so no file needs the tail-read.

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/foundation/id_name.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

enum class UiPrimType : u32 { Text = 1, Group = 2, Sprite = 3, ChildCanvas = 8 };   // 4, 6, 7 are carried [I]

struct UiPrimitive {
    std::array<u8, 224> unnamed{};   // ONLY bytes no field of this prim's type names; named ranges are zero
    u64 name{};                      // +0
    u32 type{};                      // +8
    i32 parent{};                    // +92, -1 at a root
    i32 index{};                     // +96, the prim's own row
    f32 rect[4]{};                   // +20 resolved x0, y0, x1, y1 in canvas pixels
    f32 size[2]{};                   // +84 equals the rect's extent on every stock prim
    f32 rgba[4]{};                   // +120 every type but 4 and 7, which keep other data there
    u64 resource{};                  // +136 Sprite: texture; Text: CTTFontResource; ChildCanvas: canvas (0 = unset)
    f32 uv[4]{};                     // +144 Sprite only
    u32 text_slot{};                 // +144 Text only: index into UiCanvas::u32s, which holds the pool offset
    u32 text_capacity{};             // +148 Text only: pool bytes reserved; the string ends at the first NUL
    f32 align[2]{};                  // +156 Text only [I]: 0, 0.5 or 1 on most prims
    u32 font_size{};                 // +164 Text only [I]: whole pixels
    f32 shadow_rgba[4]{};            // +176 Text only [I]
    f32 line_height{};               // +196 Text only [I]
};

struct UiBehaviour {
    std::array<u8, 88> unnamed{};    // named ranges are zero
    u64 type{};                      // +0 behaviour type hash
    u64 name{};                      // +8 equals type on 5669 of the 6508 stock infos
    u32 prim{};                      // +72 the prim it drives
    std::vector<u8> payload;         // descriptor at +16 sizes it; the bytes are opaque
};

enum class UiDecodeStatus : u8 { Honest, Unsupported, Failed };

struct UiCanvas {
    std::array<u8, 432> header_unnamed{};
    u64 header_tag{};                // +0: 4 distinct values over 277 files, so not the canvas's own name
    u32 width{}, height{};           // +12, +16 [I]
    std::vector<UiPrimitive> prims;
    std::vector<UiBehaviour> behaviours;
    std::vector<std::pair<u64, std::array<f32, 4>>> sprite_rects;
    std::vector<u32> u32s;           // pool offsets, one per text prim
    std::string pool;
    std::vector<std::array<u64, 3>> pair_map;
    UiDecodeStatus status{UiDecodeStatus::Honest};
    std::string status_reason;
};

// Failed (the header or the prim table cannot be read) is an error; Unsupported is a value with the status
// and reason set, holding whatever the walk located. encode reproduces an Honest canvas byte for byte.
Result<UiCanvas>  decode_ui_canvas(std::span<const u8>);
std::vector<u8>   encode_ui_canvas(const UiCanvas&);   // writes unnamed bytes, then every named field over them
std::string_view  text_of(const UiCanvas&, const UiPrimitive&);   // empty unless a Text prim's slot reads

struct UiCanvasClosure { u64 bytes, named, located_unnamed, unlocated; };   // padding counts as located_unnamed
UiCanvasClosure   closure_of(std::span<const u8>);

struct FieldRange {
    std::string_view name;
    u16 offset;                      // in the 224-B prim
    u16 width;
    u16 member;                      // offsetof(UiPrimitive, field)
    u16 types;                       // bit t set: named on prims of type t; kAllPrimTypes: every type
};
inline constexpr u16 kAllPrimTypes = 0xFFFF;
std::span<const FieldRange> ui_primitive_fields() noexcept;
bool field_applies(const FieldRange&, u32 prim_type) noexcept;


// ── Behaviours: the bindings that make a prim interactive (buttons, radio groups, animation states).
// The 32 type hashes are rad_hash of the class names the engine registers (the exe's "Behavior type '%s' not
// registered" table); every stock info names one of them [6508/6508]. A payload starts with the info's own
// name (+0, u64) [6508/6508]. Payloads of 64 B or more on the framed types carry one resting CTable whose
// descriptor sits at +8 (byte size +16, capacity +48, count +56) and whose entries start at +64.
std::string_view ui_behaviour_type_name(u64 type) noexcept;   // empty for a type outside the stock 32
std::span<const std::pair<u64, std::string_view>> ui_behaviour_types() noexcept;

struct UiPayloadTable { u32 stride{}, count{}; };             // entries at payload + 64
// The table when the payload is framed: data pointer 0, capacity == count, 64 + count * stride == size.
bool ui_payload_table(std::span<const u8> payload, UiPayloadTable& out) noexcept;

// The game's layout rule (UICANVAS6): a prim's rect is its parent's resolved rect scaled by the anchors (+36)
// plus the offsets (+52), in the canvas's authored size (header +20, +24; the pixel size when unset); a root's
// parent is the whole canvas. The stored +20 rect is not read: on 340 stock prims it disagrees with what the game
// draws. A parent loop resolves as a root. Rects are x0, y0, x1, y1 in authored units, one per prim.
std::array<f32, 2>              ui_canvas_authored_size(const UiCanvas&) noexcept;
std::vector<std::array<f32, 4>> ui_canvas_layout(const UiCanvas&);

// ── The frozen U0a contract (SCRIPTING_V3 §8.2). U1a, U1c and U2 build against it.
// A CanvasDoc keeps the whole original file in `bytes`; each element lists its PROVEN fields as absolute
// byte ranges into it. set_field writes into those ranges only. encode_canvas re-derives the file through the
// structural codec above and refuses (naming the first differing offset) unless it reproduces `bytes`.
// Law: encode(decode(x)) == x for every accepted file.
enum class CanvasFieldKind : u8 { Rect, Text, Color, ImageRef, FontRef, Symbol, Float, Int, Flag };
struct CanvasField   { std::string path; CanvasFieldKind kind; u32 offset; u32 width; };   // PROVEN fields only
struct CanvasElement { std::string name; u64 name_sym; u32 kind_code; std::vector<CanvasField> fields; };
struct CanvasDoc     { u64 asset{}; u32 px_w{}, px_h{}; bool framing_proven{}; std::vector<CanvasElement> elements;
                       std::vector<u8> bytes; };   // asset is not in the file: the caller sets the resource id

// An element's key (CanvasElement::name, the CanvasFieldEdit element a document stores) is the prim's name symbol
// spelled by canvas_element_name (the engine addresses elements by the rad_hash of the script's uiitemname). Text a
// person reads names an element with canvas_element_shown, never with its key. kind_code is the UiPrimType. Behaviours appear as fields of the prim
// they drive: "behaviour[k].type", "behaviour[k].name" (Symbol). Every prim also lists the layout fields the game
// reads: "offsets" (+52, Rect) and "position" (+76, 8 B, equal to the offsets' x0, y0 on every stock prim).
Result<CanvasDoc>       decode_canvas(std::span<const u8> file);
// Accepted values by width: 4 B u32/i32/f32, 8 B u64/Sym, 16 B Quat (x, y, z, w) or Bytes; Text takes Bytes
// (UTF-8 shorter than the field's capacity; the rest is NUL-filled).
Status                  set_field(CanvasDoc&, u64 element, std::string_view path, const model::FieldValue&);
Result<std::vector<u8>> encode_canvas(const CanvasDoc&);
std::string             canvas_element_name(u64 name_sym);                // the stored key; never drawn
std::string             canvas_element_shown(std::string_view element);   // id_name of a key's symbol, or a typed name
inline std::string      canvas_element_shown(u64 element) { return foundation::id_name(element, foundation::IdKind::Element); }

}  // namespace echo::codecs
