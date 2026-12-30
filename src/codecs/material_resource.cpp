// CGMaterialResourceWin10 -- see include/echo/codecs/material_resource.hpp.
//
// THE CONTAINER, read off the engine and not off a name:
//
//   CGMaterialResource::Attach(SResourceAttachContext&)
//       Attach(.., 424) into this+112, then SGMaterialData::Inspect<CPointerFixupInspector>,
//       then the EOF assert (cbinarystreaminspectorattach.h:399).  ONE stream, no sidecar.
//
//   SGMaterialData::Inspect<CPointerFixupInspector>
//       InspectTable<CTable<unsigned char>>                  at data + 40
//       InspectTable<CMap<CSymbol64, SMatPropHandle>>        at data + 96
//       InspectTable<CTable<CSymbol64>>                      at data + 160
//       InspectTable<CMap<unsigned int, unsigned int>>       at data + 216
//       InspectTable<CTable<SShaderInputData>>               at data + 280
//       InspectTable<CMap<CSymbol64, CSymbol64>>             at data + 336
//       -- CTable descriptors are 56 B, CMap descriptors 64 B; 336 + 64 = 400 leaves a 24-byte
//          tail before 424, and the header tiles exactly.
//
//   Element strides and alignment floors are the literal multipliers and clamps inside each
//   instantiation:
//       CTable<unsigned char>            1  / 1
//       CMap<CSymbol64,SMatPropHandle>  16  / 8
//       CTable<CSymbol64>                8  / 8
//       CMap<unsigned,unsigned>          8  / 4
//       CTable<SShaderInputData>        32  / 8
//       CMap<CSymbol64,CSymbol64>       16  / 8
//
//   Alignment padding is REAL here (unlike CGMeshListResource): the property blob has floor 1, so
//   it can leave the cursor 4-aligned but not 8-aligned and the next table pads.  735 runs of 4
//   bytes over the stock bucket, 2,940 bytes, all zero.
//
//   LAW D1 -- size == element_size * CAPACITY, never count.  Falsifiable here: capacity != count on
//   94 / 1,454 / 1,347 / 36 / 337 / 1,347 stock files for the six slots.

#include "echo/codecs/material_resource.hpp"

#include <algorithm>
#include <cstring>

namespace echo::codecs {
namespace {

constexpr std::size_t kHeadBytes = 424;

struct Slot {
    std::size_t desc_off;
    std::size_t desc_bytes;
    std::size_t elem;
    std::size_t floor;
};

// Inspect order.  The array index is also the index into MaterialResource::desc[].
constexpr Slot kSlots[6] = {
    {40, 56, 1, 1},     // properties
    {96, 64, 16, 8},    // prop_handles
    {160, 56, 8, 8},    // uv_sets
    {216, 64, 8, 4},    // u32_map
    {280, 56, 32, 8},   // shader_inputs
    {336, 64, 16, 8},   // texture_bindings
};

std::uint16_t rd16(const std::uint8_t* p) {
    std::uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
std::uint32_t rd32(const std::uint8_t* p) {
    std::uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
std::uint64_t rd64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}
void wr16(std::uint8_t* p, std::uint16_t v) { std::memcpy(p, &v, 2); }
void wr32(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }
void wr64(std::uint8_t* p, std::uint64_t v) { std::memcpy(p, &v, 8); }

std::size_t align_up(std::size_t x, std::size_t a) {
    return (a <= 1) ? x : ((x + a - 1) & ~(a - 1));
}

void push16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&v),
               reinterpret_cast<const std::uint8_t*>(&v) + 2);
}
void push32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&v),
               reinterpret_cast<const std::uint8_t*>(&v) + 4);
}
void push64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&v),
               reinterpret_cast<const std::uint8_t*>(&v) + 8);
}

// The comparison the engine's own binary searches make: __int64, i.e. SIGNED.
bool key_less(std::uint64_t a, std::uint64_t b) {
    return static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b);
}

}  // namespace

bool material_type_is_main_pass(std::uint16_t t) noexcept {
    return (t >= 1 && t < 15 && ((0x3E1Fu >> (t - 1)) & 1u) != 0u) || t == 15;
}
bool material_type_is_transparent(std::uint16_t t) noexcept {
    return (t >= 2 && t < 15 && ((0x160Fu >> (t - 2)) & 1u) != 0u) || t == 15;
}
bool material_type_is_shadow(std::uint16_t t) noexcept {
    return (t < 14 && ((0x2437u >> t) & 1u) != 0u) || t == 12;
}
bool material_type_is_prepass(std::uint16_t t) noexcept {
    return (t <= 10 && ((0x423u >> t) & 1u) != 0u) || t == 13;
}

std::optional<EngineBlendState> engine_blend_state(std::uint16_t blend_mode) noexcept {
    // Most cases fall through the switch's shared tail, which sets the alpha factors to ONE, ONE.
    const auto on = [](std::uint8_t op, std::uint8_t src, std::uint8_t dst) {
        return EngineBlendState{true, false, op, op, src, dst, 1, 1, 15};
    };
    switch (blend_mode) {
        case 0: return EngineBlendState{false, false, 0, 0, 1, 1, 1, 1, 15};
        case 1: return on(0, 1, 1);
        case 2: return on(3, 1, 1);
        case 3: return on(0, 8, 0);
        case 4: case 13: return on(1, 1, 1);
        case 5: case 14: return on(2, 1, 1);
        case 6: return on(0, 1, 9);
        case 7: return on(0, 4, 5);
        case 8: return on(0, 4, 1);
        case 9: return on(3, 4, 1);
        case 10: { EngineBlendState s = on(0, 4, 5); s.write_mask = 7; return s; }
        case 11: { EngineBlendState s = on(0, 1, 5); s.dst_alpha = 5; return s; }
        case 12: return on(0, 1, 15);
        case 15: return EngineBlendState{false, true, 0, 0, 1, 1, 1, 1, 15};
        case 16: return EngineBlendState{false, false, 0, 0, 1, 1, 1, 1, 0};
        case 17: return on(4, 1, 1);
        case 18: case 19: case 20: case 21:
        case 22: case 23: case 24: case 25: {
            EngineBlendState s = on(blend_mode <= 21 ? 2 : 1, 1, 1);
            s.write_mask = static_cast<std::uint8_t>(1u << ((blend_mode - 18u) % 4u));   // R, G, B, A
            return s;
        }
        default: return std::nullopt;
    }
}

const MatPropHandle* MaterialResource::find_property(std::uint64_t name) const noexcept {
    std::size_t lo = 0;
    std::size_t hi = prop_handles.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (key_less(prop_handles[mid].first, name)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < prop_handles.size() && prop_handles[lo].first == name) return &prop_handles[lo].second;
    return nullptr;
}

const std::uint64_t* MaterialResource::find_texture(std::uint64_t input_name) const noexcept {
    if (!overrides_textures()) return nullptr;
    std::size_t lo = 0;
    std::size_t hi = texture_bindings.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (key_less(texture_bindings[mid].first, input_name)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < texture_bindings.size() && texture_bindings[lo].first == input_name) {
        return &texture_bindings[lo].second;
    }
    return nullptr;
}

std::vector<float> MaterialResource::property_floats(const MatPropHandle& h) const {
    std::vector<float> out;
    if (!h.valid() || (h.size % 4u) != 0u) return out;
    const std::size_t first = h.offset / 4u;
    const std::size_t n = h.size / 4u;
    if ((h.offset % 4u) != 0u || first + n > properties.size()) return out;
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t bits = properties[first + i];
        float f = 0.0f;
        std::memcpy(&f, &bits, 4);
        out[i] = f;
    }
    return out;
}

bool MaterialReader::decode(const std::vector<std::uint8_t>& blob, std::string& error) {
    res_ = MaterialResource();
    closed_ = false;
    pad_bytes_ = 0;
    if (blob.size() < kHeadBytes) {
        error = "shorter than the 424-byte header";
        return false;
    }
    const std::uint8_t* b = blob.data();

    res_.head_symbol = rd64(b + 0);
    for (int i = 0; i < 4; ++i) res_.color_bits[i] = rd32(b + 8 + 4 * i);
    res_.blend_mode = rd16(b + 24);
    res_.material_type = rd16(b + 26);
    res_.flags = rd32(b + 28);
    res_.unk32_bits = rd32(b + 32);
    res_.unk36 = rd32(b + 36);
    res_.class_symbol = rd64(b + 400);
    res_.tail408 = rd32(b + 408);
    res_.tail412 = rd32(b + 412);
    res_.tail416 = rd64(b + 416);

    std::size_t body[6] = {0, 0, 0, 0, 0, 0};
    std::size_t cursor = kHeadBytes;
    for (std::size_t s = 0; s < 6; ++s) {
        const Slot& sl = kSlots[s];
        MaterialTableDesc& d = res_.desc[s];
        const std::uint8_t* p = b + sl.desc_off;
        d.p_data = rd64(p + 0);
        d.size = rd64(p + 8);
        d.p_allocator = rd64(p + 16);
        d.alignment = rd32(p + 24);
        d.flags = rd32(p + 28);
        d.grow = rd64(p + 32);
        d.capacity = rd64(p + 40);
        d.count = rd64(p + 48);
        d.cmap_tail = (sl.desc_bytes == 64) ? rd64(p + 56) : 0;

        if (d.size != static_cast<std::uint64_t>(sl.elem) * d.capacity) {
            error = "LAW D1: descriptor size is not element_size * capacity";
            return false;
        }
        if (d.count > d.capacity) {
            error = "descriptor count exceeds capacity";
            return false;
        }
        if (d.count == 0) {           // LAW: empty tables skip alignment entirely
            body[s] = cursor;
            continue;
        }
        const std::size_t a = (std::max)(static_cast<std::size_t>(d.alignment), sl.floor);
        const std::size_t next = align_up(cursor, a);
        if (next > blob.size()) {
            error = "alignment pad runs past EOF";
            return false;
        }
        for (std::size_t i = cursor; i < next; ++i) {
            if (blob[i] != 0) {
                error = "non-zero alignment pad";
                return false;
            }
        }
        pad_bytes_ += next - cursor;
        cursor = next;
        const std::size_t bytes = sl.elem * static_cast<std::size_t>(d.count);
        if (cursor + bytes > blob.size()) {
            error = "table payload runs past EOF";
            return false;
        }
        body[s] = cursor;
        cursor += bytes;
    }
    if (cursor != blob.size()) {
        error = "the walk did not land on EOF";
        return false;
    }
    closed_ = true;

    // properties: u32 words
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[0].count);
        if ((n % 4u) != 0u) {
            error = "the property blob is not a multiple of 4 bytes";
            return false;
        }
        res_.properties.resize(n / 4);
        for (std::size_t i = 0; i < n / 4; ++i) res_.properties[i] = rd32(b + body[0] + 4 * i);
    }
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[1].count);
        res_.prop_handles.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint8_t* p = b + body[1] + 16 * i;
            const std::uint64_t v = rd64(p + 8);
            MatPropHandle h;
            h.offset = static_cast<std::uint32_t>(v & 0xFFFFFFFFull);
            h.size = static_cast<std::uint16_t>((v >> 32) & 0xFFFFull);
            h.colorspace = static_cast<std::uint16_t>((v >> 48) & 0xFFFFull);
            res_.prop_handles[i] = {rd64(p + 0), h};
        }
    }
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[2].count);
        res_.uv_sets.resize(n);
        for (std::size_t i = 0; i < n; ++i) res_.uv_sets[i] = rd64(b + body[2] + 8 * i);
    }
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[3].count);
        res_.u32_map.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint8_t* p = b + body[3] + 8 * i;
            res_.u32_map[i] = {rd32(p + 0), rd32(p + 4)};
        }
    }
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[4].count);
        res_.shader_inputs.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint8_t* p = b + body[4] + 32 * i;
            MaterialShaderInput& r = res_.shader_inputs[i];
            r.inputname = rd64(p + 0);
            r.textureassetid = rd64(p + 8);
            r.type = rd16(p + 16);
            r.layer = rd16(p + 18);
            r.engineresource = p[20];
            r.excludefromstreaming = p[21];
            r.slot = rd16(p + 22);
            r.uscale_bits = rd32(p + 24);
            r.vscale_bits = rd32(p + 28);
        }
    }
    {
        const std::size_t n = static_cast<std::size_t>(res_.desc[5].count);
        res_.texture_bindings.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint8_t* p = b + body[5] + 16 * i;
            res_.texture_bindings[i] = {rd64(p + 0), rd64(p + 8)};
        }
    }
    return true;
}

std::vector<std::uint8_t> encode_material_resource(const MaterialResource& res) {
    std::vector<std::uint8_t> out(kHeadBytes, 0);
    std::uint8_t* b = out.data();
    wr64(b + 0, res.head_symbol);
    for (int i = 0; i < 4; ++i) wr32(b + 8 + 4 * i, res.color_bits[i]);
    wr16(b + 24, res.blend_mode);
    wr16(b + 26, res.material_type);
    wr32(b + 28, res.flags);
    wr32(b + 32, res.unk32_bits);
    wr32(b + 36, res.unk36);
    wr64(b + 400, res.class_symbol);
    wr32(b + 408, res.tail408);
    wr32(b + 412, res.tail412);
    wr64(b + 416, res.tail416);
    // The counts are DERIVED from the model's vectors and the sizes from LAW D1, so editing a
    // table changes the emitted descriptor.  Only `capacity` is carried: it exceeds `count` on
    // 94 / 1,454 / 1,347 / 36 / 337 / 1,347 stock files and nothing in the model can re-derive it.
    const std::uint64_t counts[6] = {
        static_cast<std::uint64_t>(res.properties.size()) * 4u,
        res.prop_handles.size(),
        res.uv_sets.size(),
        res.u32_map.size(),
        res.shader_inputs.size(),
        res.texture_bindings.size(),
    };
    for (std::size_t s = 0; s < 6; ++s) {
        const Slot& sl = kSlots[s];
        const MaterialTableDesc& d = res.desc[s];
        const std::uint64_t cap = (std::max)(d.capacity, counts[s]);
        std::uint8_t* p = b + sl.desc_off;
        wr64(p + 0, d.p_data);
        wr64(p + 8, static_cast<std::uint64_t>(sl.elem) * cap);
        wr64(p + 16, d.p_allocator);
        wr32(p + 24, d.alignment);
        wr32(p + 28, d.flags);
        wr64(p + 32, d.grow);
        wr64(p + 40, cap);
        wr64(p + 48, counts[s]);
        if (sl.desc_bytes == 64) wr64(p + 56, d.cmap_tail);
    }

    for (std::size_t s = 0; s < 6; ++s) {
        const Slot& sl = kSlots[s];
        const MaterialTableDesc& d = res.desc[s];
        if (counts[s] == 0) continue;
        const std::size_t a = (std::max)(static_cast<std::size_t>(d.alignment), sl.floor);
        out.resize(align_up(out.size(), a), 0);
        switch (s) {
            case 0:
                for (std::uint32_t w : res.properties) push32(out, w);
                break;
            case 1:
                for (const auto& kv : res.prop_handles) {
                    push64(out, kv.first);
                    push64(out, static_cast<std::uint64_t>(kv.second.offset)
                                    | (static_cast<std::uint64_t>(kv.second.size) << 32)
                                    | (static_cast<std::uint64_t>(kv.second.colorspace) << 48));
                }
                break;
            case 2:
                for (std::uint64_t v : res.uv_sets) push64(out, v);
                break;
            case 3:
                for (const auto& kv : res.u32_map) {
                    push32(out, kv.first);
                    push32(out, kv.second);
                }
                break;
            case 4:
                for (const auto& r : res.shader_inputs) {
                    push64(out, r.inputname);
                    push64(out, r.textureassetid);
                    push16(out, r.type);
                    push16(out, r.layer);
                    out.push_back(r.engineresource);
                    out.push_back(r.excludefromstreaming);
                    push16(out, r.slot);
                    push32(out, r.uscale_bits);
                    push32(out, r.vscale_bits);
                }
                break;
            default:
                for (const auto& kv : res.texture_bindings) {
                    push64(out, kv.first);
                    push64(out, kv.second);
                }
                break;
        }
    }
    return out;
}

std::vector<std::uint8_t> MaterialReader::encode() const { return encode_material_resource(res_); }

}  // namespace echo::codecs
