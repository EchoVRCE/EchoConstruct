#include <echo/codecs/cr_table.hpp>

#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstring>
#include <string>

// The ONE CR component-table codec. It is DESCRIPTOR-SHAPED: it reads the fixed header the type's
// layout declares, walks the descriptors that header holds, and then walks the descriptors nested
// INSIDE each record, recursively. Nothing here is per-type; every type-specific fact is data in
// `registry::CrLayout` (03 §1).
//
// The three FMT-Laws it obeys live in codec_bytes/rad_table.hpp and are not restated here. What is
// worth stating is the shape of the walk, because the order IS the format:
//
//   the fixed header -- per TYPE, not per file: 56, 176, 232, 240, 288, 344, 360, 456, 568 and 624
//   all occur in the stock corpus
//   then, per slot in HEADER order:
//       align to max(desc.alignment, alignof(T)) -- unless count == 0, which consumes nothing and
//                                                   aligns nothing
//       count x element bytes
//       then ELEMENT-MAJOR: for each element, each of its nested CTables in descriptor order
//       (recursively), then each of its CMemBlocks
//   EOF, exactly -- the engine asserts it (cbinarystreaminspectorattach.h:399)

namespace echo::codecs {

using ValueKind = registry::ValueKind;

namespace {

using codec_bytes::align_up;
using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;
using codec_bytes::desc_is_plausible;
using codec_bytes::entry_size_of;
using codec_bytes::payload_align;
using codec_bytes::RadTableDesc;

constexpr u32 kDescSize = 56;
constexpr u32 kMemBlockSize = 32;

Diagnostic blocking(const registry::CrLayout& layout, const char* code, std::string message) {
    return {Severity::Blocking, code, std::move(message), std::string(layout.type_name),
            std::string(layout.spec_name)};
}

// ── Values ──────────────────────────────────────────────────────────────────────────────────────

model::FieldValue decode_field(const registry::FieldSpec& field, const u8* at) {
    model::FieldValue value;
    value.kind = field.kind;
    switch (field.kind) {
        case ValueKind::Sym: {
            u64 raw{};
            std::memcpy(&raw, at, 8);
            value.v = static_cast<Symbol64>(raw);
            break;
        }
        case ValueKind::U64: {
            u64 raw{};
            std::memcpy(&raw, at, 8);
            value.v = raw;
            break;
        }
        case ValueKind::I32: {
            i32 raw{};
            std::memcpy(&raw, at, 4);
            value.v = raw;
            break;
        }
        case ValueKind::F32: {
            f32 raw{};
            std::memcpy(&raw, at, 4);
            value.v = raw;
            break;
        }
        case ValueKind::Vec3: {
            Vec3 raw;
            std::memcpy(&raw, at, 12);
            value.v = raw;
            break;
        }
        case ValueKind::Quat: {
            Quat raw;
            std::memcpy(&raw, at, 16);
            value.v = raw;
            break;
        }
        case ValueKind::Bytes: {
            // A FIXED inline array — SScriptCD::SStringData::value is `char[64]`. Its width is the
            // field's own, so it is content with a known extent, not a length-prefixed blob.
            std::vector<u8> raw(field.byte_size);
            std::memcpy(raw.data(), at, field.byte_size);
            value.v = std::move(raw);
            break;
        }
        default: {
            // U32 covers the narrow integers too: byte_size says how many bytes are on disk, so a
            // u16 widens on decode and narrows on author rather than acquiring a second model type.
            u32 raw = 0;
            std::memcpy(&raw, at, field.byte_size < 4 ? field.byte_size : 4);
            value.v = raw;
            break;
        }
    }
    return value;
}

bool encode_field(const registry::FieldSpec& field, const model::FieldValue& value, u8* at) {
    if (value.kind != field.kind) return false;
    switch (field.kind) {
        case ValueKind::Sym: {
            const auto* p = std::get_if<Symbol64>(&value.v);
            if (p == nullptr) return false;
            const u64 raw = static_cast<u64>(*p);
            std::memcpy(at, &raw, 8);
            return true;
        }
        case ValueKind::U64: {
            const auto* p = std::get_if<u64>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, 8);
            return true;
        }
        case ValueKind::I32: {
            const auto* p = std::get_if<i32>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, 4);
            return true;
        }
        case ValueKind::F32: {
            const auto* p = std::get_if<f32>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, 4);
            return true;
        }
        case ValueKind::Vec3: {
            const auto* p = std::get_if<Vec3>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, 12);
            return true;
        }
        case ValueKind::Quat: {
            const auto* p = std::get_if<Quat>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, 16);
            return true;
        }
        case ValueKind::Bytes: {
            const auto* p = std::get_if<std::vector<u8>>(&value.v);
            if (p == nullptr || p->size() != field.byte_size) return false;
            std::memcpy(at, p->data(), field.byte_size);
            return true;
        }
        default: {
            const auto* p = std::get_if<u32>(&value.v);
            if (p == nullptr) return false;
            std::memcpy(at, p, field.byte_size < 4 ? field.byte_size : 4);
            return true;
        }
    }
}

model::FieldValue u32_value(u32 v) {
    model::FieldValue value;
    value.kind = ValueKind::U32;
    value.v = v;
    return value;
}

model::FieldValue u64_value(u64 v) {
    model::FieldValue value;
    value.kind = ValueKind::U64;
    value.v = v;
    return value;
}

std::vector<u8> value_bytes(const model::FieldValue& value) {
    std::vector<u8> out;
    const auto put = [&out](const void* src, std::size_t size) {
        out.resize(size);
        std::memcpy(out.data(), src, size);
    };
    switch (value.kind) {
        case ValueKind::Sym: {
            const u64 raw = static_cast<u64>(std::get<Symbol64>(value.v));
            put(&raw, 8);
            break;
        }
        case ValueKind::U64: put(&std::get<u64>(value.v), 8); break;
        case ValueKind::I32: put(&std::get<i32>(value.v), 4); break;
        case ValueKind::F32: put(&std::get<f32>(value.v), 4); break;
        case ValueKind::Vec3: put(&std::get<Vec3>(value.v), 12); break;
        case ValueKind::Quat: put(&std::get<Quat>(value.v), 16); break;
        case ValueKind::Bytes: out = std::get<std::vector<u8>>(value.v); break;
        default: put(&std::get<u32>(value.v), 4); break;
    }
    return out;
}

model::FieldValue value_from_bytes(ValueKind kind, std::span<const u8> bytes) {
    model::FieldValue value;
    value.kind = kind;
    if (kind == ValueKind::Bytes) {
        value.v = std::vector<u8>(bytes.begin(), bytes.end());
        return value;
    }
    const registry::FieldSpec field{FieldId{0}, {}, kind, 0, static_cast<u32>(bytes.size())};
    return decode_field(field, bytes.data());
}

// ── The decoded tree, while the walk is in flight ───────────────────────────────────────────────

struct Nested;

// One nested table under one element: the descriptor state the file carried, plus its rows.
struct NestedTable {
    RadTableDesc        desc{};
    std::vector<Nested> rows;
};

struct MemBlock {
    u32             alignment{};
    u32             flags{};
    std::vector<u8> bytes;
};

struct Nested {
    std::span<const u8>      raw;     // into the input buffer, while decoding
    std::vector<u8>          owned;   // built from fields, while authoring
    std::vector<NestedTable> children;
    std::vector<MemBlock>    blocks;

    std::span<const u8> element() const noexcept {
        return owned.empty() ? raw : std::span<const u8>(owned);
    }
};

// One header slot's payload.
struct SlotPayload {
    RadTableDesc        desc{};
    std::span<const u8> raw;   // count x elem_size, contiguous
    std::vector<Nested> rows;
};

// ── The reader ──────────────────────────────────────────────────────────────────────────────────

class StreamReader {
public:
    StreamReader(std::span<const u8> bytes, std::span<const registry::ElementSpec> elements,
                 std::size_t header_size)
        : bytes_(bytes), elements_(elements), cursor_(header_size) {}

    const std::string& error() const noexcept { return error_; }
    std::size_t        cursor() const noexcept { return cursor_; }

    bool read_table(const RadTableDesc& desc, u32 element, std::vector<Nested>& out,
                    std::span<const u8>& raw) {
        const registry::ElementSpec& spec = elements_[element];
        if (!skip_padding(payload_align(desc, spec.align))) return false;
        const std::size_t span = static_cast<std::size_t>(desc.count) * spec.size;
        if (span > bytes_.size() - cursor_) {
            return fail("a table payload runs past the end of the file");
        }
        raw = bytes_.subspan(cursor_, span);
        cursor_ += span;
        out.resize(static_cast<std::size_t>(desc.count));
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i].raw = raw.subspan(i * spec.size, spec.size);
        }
        for (Nested& row : out) {
            if (!read_tail(spec, row)) return false;
        }
        return true;
    }

private:
    bool read_tail(const registry::ElementSpec& spec, Nested& row) {
        row.children.resize(spec.children.size());
        for (std::size_t c = 0; c < spec.children.size(); ++c) {
            const registry::ChildTableSpec& child = spec.children[c];
            ByteReader element(row.raw);
            element.seek(child.desc_offset);
            const RadTableDesc desc = codec_bytes::read_desc(element);
            if (element.failed()) return fail(element.error());
            if (!desc_is_plausible(desc)) {
                return fail("the nested descriptor '" + std::string(child.name)
                            + "' is not a RadTableDesc");
            }
            u64 entry = 0;
            if (desc.capacity != 0 && entry_size_of(desc, entry)
                && entry != elements_[child.element].size) {
                return fail("the nested table '" + std::string(child.name) + "' declares stride "
                            + std::to_string(entry) + ", the layout says "
                            + std::to_string(elements_[child.element].size));
            }
            row.children[c].desc = desc;
            std::span<const u8> ignored;
            if (!read_table(desc, child.element, row.children[c].rows, ignored)) return false;
        }
        row.blocks.resize(spec.blocks.size());
        for (std::size_t b = 0; b < spec.blocks.size(); ++b) {
            const u8* at = row.raw.data() + spec.blocks[b].desc_offset;
            u64 p_data = 0;
            u64 size = 0;
            u64 p_allocator = 0;
            MemBlock& block = row.blocks[b];
            std::memcpy(&p_data, at, 8);
            std::memcpy(&size, at + 8, 8);
            std::memcpy(&p_allocator, at + 16, 8);
            std::memcpy(&block.alignment, at + 24, 4);
            std::memcpy(&block.flags, at + 28, 4);
            if (p_data != 0 || p_allocator != 0) {
                return fail("a CMemBlock carries a live pointer, which no stock file does");
            }
            // InspectMemBlock aligns to the block's OWN alignment with no floor, and skips the
            // alignment step entirely when that alignment is 0.
            if (!skip_padding(block.alignment == 0 ? 1 : block.alignment)) return false;
            if (size > bytes_.size() - cursor_) {
                return fail("a CMemBlock payload runs past the end of the file");
            }
            const auto at_cursor = static_cast<std::ptrdiff_t>(cursor_);
            block.bytes.assign(bytes_.begin() + at_cursor,
                               bytes_.begin() + at_cursor + static_cast<std::ptrdiff_t>(size));
            cursor_ += static_cast<std::size_t>(size);
        }
        return true;
    }

    bool skip_padding(std::size_t alignment) {
        const std::size_t stop = align_up(cursor_, alignment);
        if (stop > bytes_.size()) return fail("alignment padding runs past the end of the file");
        for (std::size_t at = cursor_; at < stop; ++at) {
            if (bytes_[at] != 0) {
                return fail("alignment fill at offset " + std::to_string(at) + " is not zero");
            }
        }
        cursor_ = stop;
        return true;
    }

    bool fail(std::string message) {
        if (error_.empty()) error_ = std::move(message);
        return false;
    }

    std::span<const u8>                    bytes_;
    std::span<const registry::ElementSpec> elements_;
    std::size_t                            cursor_{0};
    std::string                            error_;
};

// ── The record's variable-length tail, flattened into (FieldId, FieldValue) pairs ───────────────
//
// One walk order, shared by both directions: nested tables in descriptor order (recursively), then
// CMemBlocks; per table `count, capacity, grow_chunk, alignment, flags`, then each row's own leaf
// fields followed by that row's own tail. Ids run sequentially from `kFieldNestedBase`, so the
// stream survives the canonical sort by FieldId and needs nothing but the layout to be read back.

class TailWriter {
public:
    TailWriter(std::span<const registry::ElementSpec> elements,
               std::vector<std::pair<FieldId, model::FieldValue>>& out)
        : elements_(elements), out_(&out) {}

    void write(const registry::ElementSpec& spec, std::span<const NestedTable> children,
               std::span<const MemBlock> blocks) {
        for (std::size_t c = 0; c < spec.children.size(); ++c) {
            write_table(elements_[spec.children[c].element], children[c]);
        }
        for (std::size_t b = 0; b < spec.blocks.size(); ++b) {
            put(u32_value(blocks[b].alignment));
            put(u32_value(blocks[b].flags));
            model::FieldValue value;
            value.kind = ValueKind::Bytes;
            value.v = blocks[b].bytes;
            put(std::move(value));
        }
    }

private:
    void write_table(const registry::ElementSpec& spec, const NestedTable& table) {
        put(u32_value(static_cast<u32>(table.rows.size())));
        put(u64_value(table.desc.capacity));
        put(u64_value(table.desc.grow_chunk));
        put(u32_value(table.desc.alignment));
        put(u32_value(table.desc.flags));
        for (const Nested& row : table.rows) {
            const std::span<const u8> raw = row.element();
            for (const registry::FieldSpec& field : spec.fields) {
                put(decode_field(field, raw.data() + field.byte_offset));
            }
            write(spec, row.children, row.blocks);
        }
    }

    void put(model::FieldValue value) { out_->emplace_back(FieldId{next_++}, std::move(value)); }

    std::span<const registry::ElementSpec>              elements_;
    std::vector<std::pair<FieldId, model::FieldValue>>* out_;
    u32                                                 next_{static_cast<u32>(registry::kFieldNestedBase)};
};

// The inverse. A stream that runs out, or holds a value of the wrong kind, is a Blocking failure —
// never a zero-filled default, because that re-authors to different bytes with no diagnostic.
class TailReader {
public:
    TailReader(std::span<const registry::ElementSpec> elements,
               std::span<const std::pair<FieldId, model::FieldValue>> fields)
        : elements_(elements), fields_(fields) {}

    const std::string& error() const noexcept { return error_; }
    bool               exhausted() const noexcept { return at_ == fields_.size(); }

    bool read(const registry::ElementSpec& spec, std::vector<NestedTable>& children,
              std::vector<MemBlock>& blocks) {
        children.resize(spec.children.size());
        for (std::size_t c = 0; c < spec.children.size(); ++c) {
            if (!read_table(elements_[spec.children[c].element], children[c])) return false;
        }
        blocks.resize(spec.blocks.size());
        for (std::size_t b = 0; b < spec.blocks.size(); ++b) {
            if (!take_u32(blocks[b].alignment) || !take_u32(blocks[b].flags)) return false;
            const model::FieldValue* value = take();
            if (value == nullptr) return false;
            const auto* raw = std::get_if<std::vector<u8>>(&value->v);
            if (raw == nullptr) return fail("a CMemBlock payload is not a Bytes value");
            blocks[b].bytes = *raw;
        }
        return true;
    }

private:
    bool read_table(const registry::ElementSpec& spec, NestedTable& table) {
        u32 count = 0;
        u64 capacity = 0;
        u64 grow_chunk = 0;
        u32 alignment = 0;
        u32 flags = 0;
        if (!take_u32(count) || !take_u64(capacity) || !take_u64(grow_chunk) || !take_u32(alignment)
            || !take_u32(flags)) {
            return false;
        }
        // LAW D1: `capacity` is carried state, raised only when the rows outgrow it — exactly what
        // SResource::Grow would do.
        table.desc.alignment = alignment;
        table.desc.flags = flags;
        table.desc.grow_chunk = grow_chunk;
        table.desc.capacity = capacity > count ? capacity : count;
        table.desc.count = count;
        table.desc.size = static_cast<u64>(spec.size) * table.desc.capacity;
        table.rows.resize(count);
        for (Nested& row : table.rows) {
            row.owned.assign(spec.size, 0);
            for (const registry::FieldSpec& field : spec.fields) {
                const model::FieldValue* value = take();
                if (value == nullptr) return false;
                if (!encode_field(field, *value, row.owned.data() + field.byte_offset)) {
                    return fail("nested field '" + std::string(field.name)
                                + "' holds a value of the wrong kind");
                }
            }
            if (!read(spec, row.children, row.blocks)) return false;
            for (std::size_t c = 0; c < spec.children.size(); ++c) {
                ByteWriter one;
                codec_bytes::write_desc(one, row.children[c].desc);
                std::memcpy(row.owned.data() + spec.children[c].desc_offset, one.bytes().data(),
                            kDescSize);
            }
            for (std::size_t b = 0; b < spec.blocks.size(); ++b) {
                u8* at = row.owned.data() + spec.blocks[b].desc_offset;
                const u64 size = row.blocks[b].bytes.size();
                std::memcpy(at + 8, &size, 8);
                std::memcpy(at + 24, &row.blocks[b].alignment, 4);
                std::memcpy(at + 28, &row.blocks[b].flags, 4);
            }
        }
        return true;
    }

    const model::FieldValue* take() {
        if (at_ >= fields_.size()) {
            fail("the nested tail ended early");
            return nullptr;
        }
        return &fields_[at_++].second;
    }

    bool take_u32(u32& out) {
        const model::FieldValue* value = take();
        if (value == nullptr) return false;
        const auto* p = std::get_if<u32>(&value->v);
        if (p == nullptr) return fail("a nested table header field is not a U32");
        out = *p;
        return true;
    }

    bool take_u64(u64& out) {
        const model::FieldValue* value = take();
        if (value == nullptr) return false;
        const auto* p = std::get_if<u64>(&value->v);
        if (p == nullptr) return fail("a nested table header field is not a U64");
        out = *p;
        return true;
    }

    bool fail(std::string message) {
        if (error_.empty()) error_ = std::move(message);
        return false;
    }

    std::span<const registry::ElementSpec>                 elements_;
    std::span<const std::pair<FieldId, model::FieldValue>> fields_;
    std::size_t                                            at_{0};
    std::string                                            error_;
};

// The encode-side twin of StreamReader: one table's rows, then element-major children and blocks.
struct NestedWriter {
    ByteWriter*                            out;
    std::span<const registry::ElementSpec> elements;

    void write(const registry::ElementSpec& spec, const RadTableDesc& desc,
               std::span<const Nested> rows) const {
        out->align_to(payload_align(desc, spec.align));
        for (const Nested& row : rows) out->raw(row.element());
        for (const Nested& row : rows) {
            for (std::size_t c = 0; c < spec.children.size(); ++c) {
                write(elements[spec.children[c].element], row.children[c].desc,
                      row.children[c].rows);
            }
            for (std::size_t b = 0; b < spec.blocks.size(); ++b) {
                if (row.blocks[b].alignment != 0) out->align_to(row.blocks[b].alignment);
                out->raw(row.blocks[b].bytes);
            }
        }
    }
};

// ── Shared layout queries ───────────────────────────────────────────────────────────────────────

// Where each per-row slot's nested tables and blocks sit among the RECORD's. The record is the
// spine followed by the Column elements, so a slot's child at element offset `o` is the record's
// child at `slot.record_offset + o`; this resolves that once rather than per row. An entry that
// resolves to nothing is a broken layout, which `validate_layouts` reports at startup.
struct RecordMap {
    std::vector<std::vector<u32>> children;
    std::vector<std::vector<u32>> blocks;
    bool                          complete{true};
};

RecordMap record_map(const registry::CrLayout& layout,
                     std::span<const registry::ElementSpec> elements) {
    RecordMap map;
    map.children.resize(layout.slots.size());
    map.blocks.resize(layout.slots.size());
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotSpec& slot = layout.slots[s];
        if (slot.role == registry::SlotRole::Bitmap
            || slot.role == registry::SlotRole::Independent) {
            continue;
        }
        for (const registry::ChildTableSpec& child : elements[slot.element].children) {
            // The offset alone is not the identity of a nested table: two tables can sit at the
            // same place in different elements. Requiring the ELEMENT TYPE to agree as well is what
            // stops a mismatched layout from writing one table's rows through another's spec —
            // found by ablation A7, which swaps two child descriptor offsets.
            const u32 want = slot.record_offset + child.desc_offset;
            u32       at = ~u32{0};
            for (u32 i = 0; i < layout.record->children.size(); ++i) {
                if (layout.record->children[i].desc_offset == want
                    && layout.record->children[i].element == child.element) {
                    at = i;
                    break;
                }
            }
            if (at == ~u32{0}) map.complete = false;
            map.children[s].push_back(at);
        }
        for (const registry::MemBlockSpec& block : elements[slot.element].blocks) {
            const u32 want = slot.record_offset + block.desc_offset;
            u32       at = ~u32{0};
            for (u32 i = 0; i < layout.record->blocks.size(); ++i) {
                if (layout.record->blocks[i].desc_offset == want) {
                    at = i;
                    break;
                }
            }
            if (at == ~u32{0}) map.complete = false;
            map.blocks[s].push_back(at);
        }
    }
    return map;
}

// ★ THE CODEC MUST BE TOTAL OVER ITS LAYOUT, not only over its input bytes. A slot whose descriptor
//   offset runs past the header, or an element whose nested descriptor runs past the element, would
//   otherwise be a heap write through `header.data() + slot.desc_offset` — found by ablation A4/A5,
//   which swap slot offsets and shrink the header and corrupted the heap before this existed.
//   `validate_layouts()` catches the same thing at startup for the SHIPPING table; this catches it
//   for any layout, at the point of use, and turns it into a Blocking diagnostic.
bool layout_is_sane(const registry::CrLayout& layout, std::string& why) {
    const std::span<const registry::ElementSpec> elements = layout.elements;
    const auto fail = [&why](std::string message) {
        why = std::move(message);
        return false;
    };
    if (layout.record == nullptr || layout.slots.empty() || layout.spine_slot >= layout.slots.size()) {
        return fail("the layout declares no record");
    }
    std::vector<u32> pending;
    for (const registry::SlotSpec& slot : layout.slots) {
        if (slot.element >= elements.size()) return fail("a slot names an element that does not exist");
        if (slot.desc_offset + kDescSize > layout.header_size) {
            return fail("slot '" + std::string(slot.name) + "' has its descriptor outside the header");
        }
        const bool per_row = slot.role == registry::SlotRole::Spine
                             || slot.role == registry::SlotRole::Projection
                             || slot.role == registry::SlotRole::Column;
        if (per_row && slot.record_offset + elements[slot.element].size > layout.record->size) {
            return fail("slot '" + std::string(slot.name) + "' projects outside the record");
        }
        if (slot.role == registry::SlotRole::Bitmap
            && slot.bit_count_offset + 8 > layout.header_size) {
            return fail("bitmap '" + std::string(slot.name) + "' names a bit_count outside the header");
        }
        pending.push_back(slot.element);
    }
    for (const registry::HeaderScalarSpec& scalar : layout.scalars) {
        if (scalar.byte_size > 8 || scalar.byte_offset + scalar.byte_size > layout.header_size) {
            return fail("scalar '" + std::string(scalar.name) + "' lies outside the header");
        }
    }
    std::vector<bool> seen(elements.size(), false);
    const auto check_element = [&](const registry::ElementSpec& element) {
        for (const registry::FieldSpec& field : element.fields) {
            if (field.byte_offset + field.byte_size > element.size) return false;
        }
        for (const registry::ChildTableSpec& child : element.children) {
            if (child.desc_offset + kDescSize > element.size || child.element >= elements.size()) {
                return false;
            }
        }
        for (const registry::MemBlockSpec& block : element.blocks) {
            if (block.desc_offset + kMemBlockSize > element.size) return false;
        }
        return true;
    };
    if (!check_element(*layout.record)) return fail("the record's members do not fit inside it");
    while (!pending.empty()) {
        const u32 index = pending.back();
        pending.pop_back();
        if (seen[index]) continue;
        seen[index] = true;
        if (!check_element(elements[index])) {
            return fail("element '" + std::string(elements[index].name)
                        + "' has a member outside its own bytes");
        }
        for (const registry::ChildTableSpec& child : elements[index].children) {
            pending.push_back(child.element);
        }
    }
    return true;
}

bool nested_equal(const NestedTable& a, const NestedTable& b) {
    if (a.rows.size() != b.rows.size()) return false;
    if (a.desc.alignment != b.desc.alignment || a.desc.flags != b.desc.flags
        || a.desc.grow_chunk != b.desc.grow_chunk || a.desc.capacity != b.desc.capacity) {
        return false;
    }
    for (std::size_t i = 0; i < a.rows.size(); ++i) {
        const std::span<const u8> x = a.rows[i].element();
        const std::span<const u8> y = b.rows[i].element();
        if (x.size() != y.size() || std::memcmp(x.data(), y.data(), x.size()) != 0) return false;
        if (a.rows[i].children.size() != b.rows[i].children.size()) return false;
        for (std::size_t c = 0; c < a.rows[i].children.size(); ++c) {
            if (!nested_equal(a.rows[i].children[c], b.rows[i].children[c])) return false;
        }
        if (a.rows[i].blocks.size() != b.rows[i].blocks.size()) return false;
        for (std::size_t k = 0; k < a.rows[i].blocks.size(); ++k) {
            if (a.rows[i].blocks[k].alignment != b.rows[i].blocks[k].alignment
                || a.rows[i].blocks[k].flags != b.rows[i].blocks[k].flags
                || a.rows[i].blocks[k].bytes != b.rows[i].blocks[k].bytes) {
                return false;
            }
        }
    }
    return true;
}

FieldId bitmap_field(u32 index) noexcept {
    return index == 0 ? registry::kFieldBitmapBit
                      : FieldId{static_cast<u32>(registry::kFieldBitmapBit2) + index - 1};
}

// The Independent slots, seen as the children of one synthetic parent, so their rows go through the
// same flattener a record's tail does instead of acquiring a second serialisation.
std::vector<registry::ChildTableSpec> independent_children(const registry::CrLayout& layout) {
    std::vector<registry::ChildTableSpec> out;
    for (const registry::SlotSpec& slot : layout.slots) {
        if (slot.role == registry::SlotRole::Independent) out.push_back({slot.name, 0, slot.element});
    }
    return out;
}

}  // namespace

void append_empty_tail(const registry::CrLayout& layout,
                       std::vector<std::pair<FieldId, model::FieldValue>>& out) {
    const registry::ElementSpec& element = *layout.record;
    std::vector<NestedTable> children(element.children.size());
    std::vector<MemBlock>    blocks(element.blocks.size());
    for (NestedTable& table : children) table.desc.flags = 1;   // `flags` is 1 in 107,847/107,847
    for (MemBlock& block : blocks) block.flags = 1;             //   descriptors and 24/24 blocks
    TailWriter(layout.elements, out).write(element, children, blocks);
}

// ── decode ──────────────────────────────────────────────────────────────────────────────────────

Result<CrTable> decode_cr_table(const registry::CrLayout& layout, std::span<const u8> bytes) {
    std::vector<Diagnostic> diags;
    const auto fail = [&](const char* code, std::string message) {
        diags.push_back(blocking(layout, code, std::move(message)));
        return Result<CrTable>(std::move(diags));
    };

    const std::span<const registry::ElementSpec> elements = layout.elements;
    std::string why;
    if (!layout_is_sane(layout, why)) return fail("FMT.CR.LAYOUT", why);
    const RecordMap map = record_map(layout, elements);
    if (!map.complete) {
        return fail("FMT.CR.LAYOUT", "a slot holds a nested table the record does not");
    }
    if (bytes.size() < layout.header_size) {
        return fail("FMT.CR.SHORT", "file is shorter than the fixed header");
    }

    ByteReader head(bytes);
    std::vector<SlotPayload> payloads(layout.slots.size());
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        head.seek(layout.slots[s].desc_offset);
        payloads[s].desc = codec_bytes::read_desc(head);
    }
    if (head.failed()) return fail("FMT.CR.HEADER", head.error());

    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotSpec& slot = layout.slots[s];
        const RadTableDesc& desc = payloads[s].desc;
        if (!desc_is_plausible(desc)) {
            return fail("FMT.CR.DESC", "the descriptor at header offset "
                                           + std::to_string(slot.desc_offset)
                                           + " is not a RadTableDesc");
        }
        u64 entry = 0;
        if (desc.capacity != 0 && entry_size_of(desc, entry)
            && entry != elements[slot.element].size) {
            return fail("FMT.CR.STRIDE", "the descriptor at " + std::to_string(slot.desc_offset)
                                             + " has stride " + std::to_string(entry)
                                             + ", the layout declares "
                                             + std::to_string(elements[slot.element].size));
        }
    }

    const u64 row_count = payloads[layout.spine_slot].desc.count;
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotRole role = layout.slots[s].role;
        if (role == registry::SlotRole::Bitmap || role == registry::SlotRole::Independent) continue;
        if (payloads[s].desc.count != row_count) {
            return fail("FMT.CR.COUNT", "slot '" + std::string(layout.slots[s].name) + "' holds "
                                            + std::to_string(payloads[s].desc.count)
                                            + " rows, the record slot holds "
                                            + std::to_string(row_count));
        }
    }

    // The walk must land exactly on EOF: the engine asserts the same thing, and a walk that ends
    // anywhere else is a wrong layout rather than a short file.
    StreamReader reader(bytes, elements, layout.header_size);
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        if (!reader.read_table(payloads[s].desc, layout.slots[s].element, payloads[s].rows,
                               payloads[s].raw)) {
            return fail("FMT.CR.WALK",
                        "slot '" + std::string(layout.slots[s].name) + "': " + reader.error());
        }
    }
    if (reader.cursor() != bytes.size()) {
        return fail("FMT.CR.CLOSURE", "the stream walk ended at " + std::to_string(reader.cursor())
                                          + " but the file is " + std::to_string(bytes.size())
                                          + " bytes");
    }

    CrTable table;
    table.slots.reserve(layout.slots.size());
    for (const SlotPayload& payload : payloads) {
        table.slots.push_back({payload.desc.capacity, payload.desc.grow_chunk,
                               payload.desc.alignment, payload.desc.flags});
    }

    // Bitmaps. `bit_count` is the record count and the word array is ceil(bit_count / 64) words, so
    // the WORDS are derived from the per-record bits and have no second seat.
    std::vector<std::vector<bool>> bits;
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotSpec& slot = layout.slots[s];
        if (slot.role != registry::SlotRole::Bitmap) continue;
        if (slot.bitmap_index == 0) table.bitmap = table.slots[s];
        ByteReader scalar(bytes);
        scalar.seek(slot.bit_count_offset);
        const u64 bit_count = scalar.u64();
        if (scalar.failed()) return fail("FMT.CR.HEADER", scalar.error());
        if (bit_count != row_count) {
            return fail("FMT.CR.BITCOUNT", "bitmap '" + std::string(slot.name) + "' declares "
                                               + std::to_string(bit_count)
                                               + " bits, the table holds "
                                               + std::to_string(row_count) + " rows");
        }
        if (payloads[s].desc.count != (row_count + 63) / 64) {
            return fail("FMT.CR.BITWORDS", "bitmap '" + std::string(slot.name)
                                               + "' is not ceil(bit_count / 64) words");
        }
        std::vector<bool> mine(static_cast<std::size_t>(row_count), false);
        for (u64 row = 0; row < row_count; ++row) {
            u64 word = 0;
            std::memcpy(&word, payloads[s].raw.data() + (row / 64) * 8, 8);
            mine[static_cast<std::size_t>(row)] = ((word >> (row % 64)) & 1u) != 0;
        }
        bits.push_back(std::move(mine));
    }

    // The record is the spine followed by each Column element, laid end to end. Every Projection is
    // then a memcmp of a sub-range of that one buffer, so the model cannot hold two different values
    // for one fact (03 §4.0) and a file whose copies disagree is REFUSED rather than silently halved.
    std::vector<u8>          record(layout.record->size);
    std::vector<NestedTable> record_children(layout.record->children.size());
    std::vector<MemBlock>    record_blocks(layout.record->blocks.size());

    table.records.reserve(static_cast<std::size_t>(row_count));
    for (u64 row = 0; row < row_count; ++row) {
        const auto index = static_cast<std::size_t>(row);
        std::fill(record.begin(), record.end(), u8{0});
        for (std::size_t s = 0; s < layout.slots.size(); ++s) {
            const registry::SlotSpec& slot = layout.slots[s];
            if (slot.role != registry::SlotRole::Spine && slot.role != registry::SlotRole::Column) {
                continue;
            }
            std::memcpy(record.data() + slot.record_offset, payloads[s].rows[index].raw.data(),
                        elements[slot.element].size);
            for (std::size_t c = 0; c < map.children[s].size(); ++c) {
                record_children[map.children[s][c]] = payloads[s].rows[index].children[c];
            }
            for (std::size_t b = 0; b < map.blocks[s].size(); ++b) {
                record_blocks[map.blocks[s][b]] = payloads[s].rows[index].blocks[b];
            }
        }
        for (std::size_t s = 0; s < layout.slots.size(); ++s) {
            const registry::SlotSpec& slot = layout.slots[s];
            if (slot.role != registry::SlotRole::Projection) continue;
            const registry::ElementSpec& spec = elements[slot.element];
            if (std::memcmp(record.data() + slot.record_offset, payloads[s].rows[index].raw.data(),
                            spec.size)
                != 0) {
                return fail("FMT.CR.MIRROR", "row " + std::to_string(row) + ": slot '"
                                                 + std::string(slot.name)
                                                 + "' disagrees with the record it mirrors");
            }
            for (std::size_t c = 0; c < map.children[s].size(); ++c) {
                if (!nested_equal(record_children[map.children[s][c]],
                                  payloads[s].rows[index].children[c])) {
                    return fail("FMT.CR.MIRROR",
                                "row " + std::to_string(row) + ": slot '" + std::string(slot.name)
                                    + "' mirrors the record but its nested table '"
                                    + std::string(spec.children[c].name) + "' does not");
                }
            }
        }

        ComponentRecord out;
        out.slot = static_cast<u32>(row);
        for (const registry::FieldSpec& field : layout.record->fields) {
            const model::FieldValue value = decode_field(field, record.data() + field.byte_offset);
            if (field.id == registry::kFieldInstanceName) {
                out.instance_name = std::get<Symbol64>(value.v);
            } else if (field.id == registry::kFieldActorNodeId) {
                out.owner = static_cast<ActorNameHash>(static_cast<u64>(std::get<Symbol64>(value.v)));
            } else {
                out.fields.emplace_back(field.id, value);
            }
        }
        for (std::size_t b = 0; b < bits.size(); ++b) {
            if (b == 0) {
                out.bitmap_bit = bits[0][index];
            } else {
                out.fields.emplace_back(bitmap_field(static_cast<u32>(b)),
                                        u32_value(bits[b][index] ? 1u : 0u));
            }
        }
        TailWriter(elements, out.fields).write(*layout.record, record_children, record_blocks);
        table.records.push_back(std::move(out));
    }

    for (const registry::HeaderScalarSpec& scalar : layout.scalars) {
        u64 value = 0;
        std::memcpy(&value, bytes.data() + scalar.byte_offset, scalar.byte_size);
        table.scalars.push_back(value);
    }


    {
        const std::vector<registry::ChildTableSpec> children = independent_children(layout);
        const registry::ElementSpec parent{"", 0, 1, {}, children, {}};
        std::vector<NestedTable> tables;
        for (std::size_t s = 0; s < layout.slots.size(); ++s) {
            if (layout.slots[s].role != registry::SlotRole::Independent) continue;
            NestedTable& whole = tables.emplace_back();
            whole.desc = payloads[s].desc;
            whole.rows = std::move(payloads[s].rows);
        }
        TailWriter(elements, table.table_state).write(parent, tables, {});
    }

    return Result<CrTable>(std::move(table));
}

// ── author ──────────────────────────────────────────────────────────────────────────────────────

Result<std::vector<u8>> author_cr_table(const registry::CrLayout& layout, const CrTable& table) {
    std::vector<Diagnostic> diags;
    const auto fail = [&](const char* code, std::string message) {
        diags.push_back(blocking(layout, code, std::move(message)));
        return Result<std::vector<u8>>(std::move(diags));
    };

    const std::span<const registry::ElementSpec> elements = layout.elements;
    std::string why;
    if (!layout_is_sane(layout, why)) return fail("FMT.CR.LAYOUT", why);
    const RecordMap map = record_map(layout, elements);
    if (!map.complete) {
        return fail("FMT.CR.LAYOUT", "a slot holds a nested table the record does not");
    }
    if (table.slots.size() != layout.slots.size()) {
        return fail("FMT.CR.META", "the table carries metadata for a different number of slots");
    }
    if (table.scalars.size() != layout.scalars.size()) {
        return fail("FMT.CR.META", "the table carries a different number of header scalars");
    }

    // Rows are emitted in SLOT order, never in the order the model happens to hold them: other
    // files index tables by slot (a static instance's model_slot is its CStaticInstanceModelCR
    // slot), so the order is content and `canonical-ordering`'s shuffle must not move a byte.
    std::vector<const ComponentRecord*> rows;
    rows.reserve(table.records.size());
    for (const ComponentRecord& record : table.records) rows.push_back(&record);
    std::stable_sort(rows.begin(), rows.end(), [](const ComponentRecord* a, const ComponentRecord* b) {
        return a->slot < b->slot;
    });
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]->slot != i) {
            return fail("FMT.CR.SLOT",
                        "row slots are not the dense range [0, " + std::to_string(rows.size()) + ")");
        }
    }
    const u64 row_count = rows.size();

    u32 bitmap_count = 0;
    for (const registry::SlotSpec& slot : layout.slots) {
        if (slot.role == registry::SlotRole::Bitmap) ++bitmap_count;
    }

    // ★★ THE DUPLICATED BITMAP SEAT (open item D-34, owner F0-Registry). Bitmap 0's bit and
    //    `component_flags` bit 0 are ONE FACT HELD IN TWO PLACES: the engine derives the bit from
    //    the flag — `SBaseInstanceModelCD::SResource::Grow` sets the @56 bit from `flags & 1`.
    //    Round-trip cannot see the duplication, because both seats
    //    are filled from the same stock file. ★ THE DIVERGENCE APPEARS ONLY ON EDIT: the user
    //    changes the flag, the bitmap goes stale, and the exported file answers one question twice,
    //    differently. Whichever seat the engine reads, the other is a lie.
    //
    //    ★ THE RIGHT FIX IS ONE SEAT, THE BITMAP DERIVED ON EMIT. That restructures 27 locked types
    //    and is filed rather than done here. This is the cheap half: the disagreement is REFUSED,
    //    loudly and by name, instead of shipped.
    //
    //    ★ SCOPED BY MEASUREMENT, NOT BY ASSUMPTION. A Blocking check that rejects a CORRECT
    //    document is worse than the defect it guards. The derivation was published for 2 types; it
    //    was re-measured over ALL 27 bitmap-carrying types before this was made Blocking —
    //    18,297 / 18,297 rows agree on stock data, 0 unmeasured (tests/seat_guard_main.cpp §1).
    const registry::FieldSpec* flags_spec = nullptr;
    if (bitmap_count > 0) {
        for (const registry::FieldSpec& field : layout.record->fields) {
            if (field.name == "component_flags" && field.kind == ValueKind::U32
                && field.byte_size == sizeof(u32)) {
                flags_spec = &field;
            }
        }
        // A bitmap-carrying type with no flags seat to check against is a type this guard cannot
        // speak for. All 27 in the table today declare one; a new one that does not must be
        // measured, not waved through unguarded.
        if (flags_spec == nullptr) {
            return fail("FMT.CR.SEATS_UNCHECKABLE",
                        "this type carries a bitmap whose bit duplicates `component_flags` bit 0, "
                        "but its record declares no u32 `component_flags` field, so the two seats "
                        "cannot be checked against each other. Measure the pairing for this type "
                        "before exporting it.");
        }
    }

    // Every row's record, built from its fields, plus the tail rebuilt from the same list. Each slot
    // then writes its own projection of that ONE buffer.
    struct BuiltRow {
        std::vector<u8>          record;
        std::vector<NestedTable> children;
        std::vector<MemBlock>    blocks;
        std::vector<bool>        bits;
    };
    std::vector<BuiltRow> built(rows.size());
    std::vector<std::pair<FieldId, model::FieldValue>> sorted;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const ComponentRecord& record = *rows[i];
        BuiltRow& out = built[i];
        out.record.assign(layout.record->size, 0);
        out.bits.assign(bitmap_count, false);
        if (bitmap_count > 0) out.bits[0] = record.bitmap_bit;

        sorted.assign(record.fields.begin(), record.fields.end());
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        const auto lower = [&](FieldId id) {
            return std::lower_bound(sorted.begin(), sorted.end(), id,
                                    [](const auto& entry, FieldId want) { return entry.first < want; });
        };
        const auto find = [&](FieldId id) -> const model::FieldValue* {
            const auto it = lower(id);
            return it != sorted.end() && it->first == id ? &it->second : nullptr;
        };

        for (const registry::FieldSpec& field : layout.record->fields) {
            model::FieldValue value;
            if (field.id == registry::kFieldInstanceName) {
                value.kind = ValueKind::Sym;
                value.v = record.instance_name;
            } else if (field.id == registry::kFieldActorNodeId) {
                value.kind = ValueKind::Sym;
                value.v = static_cast<Symbol64>(static_cast<u64>(record.owner));
            } else {
                const model::FieldValue* held = find(field.id);
                if (held == nullptr) {
                    return fail("FMT.CR.FIELD", "row " + std::to_string(record.slot)
                                                    + " is missing field '"
                                                    + std::string(field.name) + "'");
                }
                value = *held;
            }
            if (!encode_field(field, value, out.record.data() + field.byte_offset)) {
                return fail("FMT.CR.FIELDKIND", "row " + std::to_string(record.slot) + ": field '"
                                                    + std::string(field.name)
                                                    + "' holds a value of the wrong kind");
            }
        }
        // Read back out of the ENCODED record, so the guard compares the bytes that will actually
        // ship rather than an intermediate that might not survive `encode_field`.
        if (flags_spec != nullptr) {
            u32 flags = 0;
            std::memcpy(&flags, out.record.data() + flags_spec->byte_offset, sizeof flags);
            const bool from_flags = (flags & 1u) != 0;
            if (out.bits[0] != from_flags) {
                return fail("FMT.CR.SEATS",
                            "row " + std::to_string(record.slot) + ": the bitmap bit says "
                                + (out.bits[0] ? "1" : "0") + " and `component_flags` bit 0 says "
                                + (from_flags ? "1" : "0")
                                + ". These are ONE fact with two seats in the model - the engine "
                                  "derives the bit from the flag - so a file carrying both answers "
                                  "is corrupt whichever seat the engine reads. Refusing rather than "
                                  "picking one and calling it the edit.");
            }
        }
        for (u32 b = 1; b < bitmap_count; ++b) {
            const model::FieldValue* held = find(bitmap_field(b));
            const auto* p = held == nullptr ? nullptr : std::get_if<u32>(&held->v);
            if (p == nullptr) {
                return fail("FMT.CR.FIELD", "row " + std::to_string(record.slot)
                                                + " is missing bitmap bit " + std::to_string(b));
            }
            out.bits[b] = *p != 0;
        }

        const auto tail_begin = lower(registry::kFieldNestedBase);
        TailReader tail(elements, {sorted.data() + (tail_begin - sorted.begin()),
                                   static_cast<std::size_t>(sorted.end() - tail_begin)});
        if (!tail.read(*layout.record, out.children, out.blocks)) {
            return fail("FMT.CR.TAIL", "row " + std::to_string(record.slot) + ": " + tail.error());
        }
        if (!tail.exhausted()) {
            return fail("FMT.CR.TAIL", "row " + std::to_string(record.slot)
                                           + " carries more nested state than its layout describes");
        }
        // The descriptors the RECORD holds are derived from the tail, so a table whose rows were
        // edited cannot keep a stale count.
        for (std::size_t c = 0; c < layout.record->children.size(); ++c) {
            ByteWriter one;
            codec_bytes::write_desc(one, out.children[c].desc);
            std::memcpy(out.record.data() + layout.record->children[c].desc_offset,
                        one.bytes().data(), kDescSize);
        }
        for (std::size_t b = 0; b < layout.record->blocks.size(); ++b) {
            u8* at = out.record.data() + layout.record->blocks[b].desc_offset;
            std::memset(at, 0, kMemBlockSize);
            const u64 size = out.blocks[b].bytes.size();
            std::memcpy(at + 8, &size, 8);
            std::memcpy(at + 24, &out.blocks[b].alignment, 4);
            std::memcpy(at + 28, &out.blocks[b].flags, 4);
        }
    }

    // The Independent slots' rows, read back through the same flattener.
    std::vector<NestedTable> independent;
    {
        const std::vector<registry::ChildTableSpec> children = independent_children(layout);
        const registry::ElementSpec parent{"", 0, 1, {}, children, {}};
        std::vector<MemBlock> none;
        TailReader tail(elements, table.table_state);
        if (!tail.read(parent, independent, none)) {
            return fail("FMT.CR.TAIL", "the table-level state: " + tail.error());
        }
        if (!tail.exhausted()) {
            return fail("FMT.CR.TAIL",
                        "the table carries more table-level state than its layout describes");
        }
    }

    std::vector<u8>           header(layout.header_size, 0);
    std::vector<RadTableDesc> descs(layout.slots.size());
    std::size_t               independent_at = 0;
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotSpec& slot = layout.slots[s];
        const TableSlotMeta&      meta = table.slots[s];
        RadTableDesc&             desc = descs[s];
        u64                       count = row_count;
        if (slot.role == registry::SlotRole::Bitmap) {
            count = (row_count + 63) / 64;
        } else if (slot.role == registry::SlotRole::Independent) {
            count = independent[independent_at++].rows.size();
        }
        if (meta.capacity < count) {
            return fail("FMT.CR.CAPACITY", "slot '" + std::string(slot.name) + "': capacity "
                                               + std::to_string(meta.capacity)
                                               + " is below the row count " + std::to_string(count));
        }
        desc.alignment = meta.alignment;
        desc.flags = meta.flags;
        desc.grow_chunk = meta.grow_chunk;
        desc.capacity = meta.capacity;
        desc.count = count;
        // LAW D1: the memory-block size is entry_size x CAPACITY. The count form closes on every
        // stock file whose capacity happens to equal its count and re-authors none of the rest.
        desc.size = static_cast<u64>(elements[slot.element].size) * meta.capacity;
        ByteWriter one;
        codec_bytes::write_desc(one, desc);
        std::memcpy(header.data() + slot.desc_offset, one.bytes().data(), kDescSize);
        if (slot.role == registry::SlotRole::Bitmap) {
            std::memcpy(header.data() + slot.bit_count_offset, &row_count, sizeof row_count);
        }
    }
    for (std::size_t i = 0; i < layout.scalars.size(); ++i) {
        std::memcpy(header.data() + layout.scalars[i].byte_offset, &table.scalars[i],
                    layout.scalars[i].byte_size);
    }

    ByteWriter         out;
    const NestedWriter nested{&out, elements};
    out.raw(header);

    independent_at = 0;
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        const registry::SlotSpec&    slot = layout.slots[s];
        const registry::ElementSpec& spec = elements[slot.element];
        if (slot.role == registry::SlotRole::Independent) {
            nested.write(spec, descs[s], independent[independent_at++].rows);
            continue;
        }
        out.align_to(payload_align(descs[s], spec.align));
        if (slot.role == registry::SlotRole::Bitmap) {
            std::vector<u64> words(static_cast<std::size_t>((row_count + 63) / 64), 0);
            for (std::size_t row = 0; row < rows.size(); ++row) {
                if (built[row].bits[slot.bitmap_index]) words[row / 64] |= (u64{1} << (row % 64));
            }
            for (u64 word : words) out.u64(word);
            continue;
        }
        for (const BuiltRow& row : built) {
            out.raw({row.record.data() + slot.record_offset, spec.size});
        }
        for (const BuiltRow& row : built) {
            for (std::size_t c = 0; c < map.children[s].size(); ++c) {
                const NestedTable& child = row.children[map.children[s][c]];
                nested.write(elements[spec.children[c].element], child.desc, child.rows);
            }
            for (std::size_t b = 0; b < map.blocks[s].size(); ++b) {
                const MemBlock& block = row.blocks[map.blocks[s][b]];
                if (block.alignment != 0) out.align_to(block.alignment);
                out.raw(block.bytes);
            }
        }
    }

    return Result<std::vector<u8>>(out.take());
}

// ── The per-table metadata, carried as an Opaque resource ───────────────────────────────────────
// Sequential FieldIds so the body is ordinary typed model state rather than a blob: capacity,
// grow_chunk, alignment and flags per slot, then the fixed header's own scalars, then the rows of
// every slot whose row count is not the record count.
namespace {
constexpr u32 kMetaFieldsPerSlot = 4;

void push_u64(model::OpaqueBody& body, u32 id, u64 value) {
    model::OpaqueRawField field;
    field.id = FieldId{id};
    field.kind = ValueKind::U64;
    field.bytes.resize(8);
    std::memcpy(field.bytes.data(), &value, 8);
    body.fields.push_back(std::move(field));
}

bool pull_u64(const model::OpaqueBody& body, u32 id, u64& out) {
    const auto it = std::find_if(body.fields.begin(), body.fields.end(),
                                 [&](const model::OpaqueRawField& f) { return f.id == FieldId{id}; });
    if (it == body.fields.end() || it->bytes.size() != 8) return false;
    std::memcpy(&out, it->bytes.data(), 8);
    return true;
}
}  // namespace

model::OpaqueBody table_meta_to_body(const registry::CrLayout&, const CrTable& table,
                                     SpecId layout_spec) {
    model::OpaqueBody body;
    body.layout = layout_spec;
    u32 id = 0;
    for (const TableSlotMeta& meta : table.slots) {
        push_u64(body, id++, meta.capacity);
        push_u64(body, id++, meta.grow_chunk);
        push_u64(body, id++, meta.alignment);
        push_u64(body, id++, meta.flags);
    }
    for (u64 scalar : table.scalars) push_u64(body, id++, scalar);
    for (const auto& entry : table.table_state) {
        model::OpaqueRawField field;
        field.id = FieldId{id++};
        field.kind = entry.second.kind;
        field.bytes = value_bytes(entry.second);
        body.fields.push_back(std::move(field));
    }
    return body;
}

Result<CrTable> table_meta_from_body(const registry::CrLayout& layout, const model::OpaqueBody& body) {
    CrTable table;
    table.slots.resize(layout.slots.size());
    u32 id = 0;
    for (TableSlotMeta& meta : table.slots) {
        u64 values[kMetaFieldsPerSlot]{};
        for (u32 k = 0; k < kMetaFieldsPerSlot; ++k) {
            if (!pull_u64(body, id++, values[k])) {
                return Result<CrTable>(std::vector<Diagnostic>{
                    blocking(layout, "FMT.CR.META", "the carried table metadata is incomplete")});
            }
        }
        meta.capacity = values[0];
        meta.grow_chunk = values[1];
        meta.alignment = static_cast<u32>(values[2]);
        meta.flags = static_cast<u32>(values[3]);
    }
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        if (layout.slots[s].role == registry::SlotRole::Bitmap
            && layout.slots[s].bitmap_index == 0) {
            table.bitmap = table.slots[s];
        }
    }
    // Tables the editor started from nothing used to be saved without their header scalars.
    const bool no_scalars = body.fields.size() == layout.slots.size() * kMetaFieldsPerSlot;
    for (std::size_t i = 0; i < layout.scalars.size(); ++i) {
        u64 value = 0;
        if (!pull_u64(body, id++, value) && !no_scalars) {
            return Result<CrTable>(std::vector<Diagnostic>{
                blocking(layout, "FMT.CR.META", "the carried header scalars are incomplete")});
        }
        table.scalars.push_back(value);
    }
    for (const model::OpaqueRawField& field : body.fields) {
        if (static_cast<u32>(field.id) < id) continue;
        table.table_state.emplace_back(field.id, value_from_bytes(field.kind, field.bytes));
    }
    return Result<CrTable>(std::move(table));
}

namespace {
bool holds_its_width(const model::OpaqueRawField& field) {
    switch (field.kind) {
        case ValueKind::U32:
        case ValueKind::I32:
        case ValueKind::F32: return field.bytes.size() == 4;
        case ValueKind::U64:
        case ValueKind::Sym: return field.bytes.size() == 8;
        case ValueKind::Vec3: return field.bytes.size() == 12;
        case ValueKind::Quat: return field.bytes.size() == 16;
        case ValueKind::Bytes: return true;
        default: return false;
    }
}
}  // namespace

bool is_canonical_table_state(const registry::CrLayout& layout, const model::OpaqueBody& body, SpecId layout_spec) {
    if (body.layout != layout_spec) return false;
    const std::size_t slot_words = layout.slots.size() * kMetaFieldsPerSlot;
    const std::size_t meta = slot_words + layout.scalars.size();
    if (body.fields.size() < meta) return false;
    for (std::size_t i = 0; i < body.fields.size(); ++i) {
        const model::OpaqueRawField& field = body.fields[i];
        if (static_cast<u32>(field.id) != i) return false;
        if (i >= meta) {
            if (!holds_its_width(field)) return false;
            continue;
        }
        if (field.kind != ValueKind::U64 || field.bytes.size() != 8) return false;
        const std::size_t word = i % kMetaFieldsPerSlot;
        u64 value = 0;
        std::memcpy(&value, field.bytes.data(), 8);
        // TableSlotMeta holds alignment and flags as u32
        if (i < slot_words && (word == 2 || word == 3) && value > 0xFFFFFFFFull) return false;
    }
    return true;
}

std::optional<std::vector<IndependentSpan>> independent_spans(const registry::CrLayout& layout, const model::OpaqueBody& body) {
    const auto holds = [&](std::size_t i, ValueKind kind, std::size_t size) {
        return i < body.fields.size() && body.fields[i].kind == kind && body.fields[i].bytes.size() == size;
    };
    std::vector<IndependentSpan> out;
    std::size_t at = layout.slots.size() * kMetaFieldsPerSlot + layout.scalars.size();
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        if (layout.slots[s].role != registry::SlotRole::Independent) continue;
        const registry::ElementSpec& spec = layout.elements[layout.slots[s].element];
        if (!spec.children.empty() || !spec.blocks.empty()) return std::nullopt;
        if (!holds(at, ValueKind::U32, 4) || !holds(at + 1, ValueKind::U64, 8) || !holds(at + 2, ValueKind::U64, 8)
            || !holds(at + 3, ValueKind::U32, 4) || !holds(at + 4, ValueKind::U32, 4)) {
            return std::nullopt;
        }
        u32 rows = 0;
        std::memcpy(&rows, body.fields[at].bytes.data(), 4);
        const IndependentSpan span{s, at, at + 5, rows, spec.fields.size()};
        at = span.first_row + static_cast<std::size_t>(rows) * span.fields_per_row;
        if (at > body.fields.size()) return std::nullopt;
        out.push_back(span);
    }
    if (at != body.fields.size()) return std::nullopt;
    return out;
}

Result<std::vector<IndependentRows>> independent_rows(const registry::CrLayout& layout, const CrTable& table) {
    using Out = std::vector<IndependentRows>;
    const std::vector<registry::ChildTableSpec> children = independent_children(layout);
    const registry::ElementSpec parent{"", 0, 1, {}, children, {}};
    std::vector<NestedTable> tables;
    std::vector<MemBlock>    none;
    TailReader tail(layout.elements, table.table_state);
    if (!tail.read(parent, tables, none) || !tail.exhausted()) {
        return Result<Out>(std::vector<Diagnostic>{blocking(layout, "FMT.CR.TAIL", "the table-level state: " + tail.error())});
    }
    Out out(tables.size());
    for (std::size_t c = 0; c < tables.size(); ++c) {
        const registry::ElementSpec& spec = layout.elements[children[c].element];
        for (const Nested& row : tables[c].rows) {
            std::vector<model::FieldValue>& values = out[c].emplace_back();
            for (const registry::FieldSpec& field : spec.fields) {
                values.push_back(decode_field(field, row.element().data() + field.byte_offset));
            }
        }
    }
    return Result<Out>(std::move(out));
}

Result<CrTable> with_independent_rows(const registry::CrLayout& layout, CrTable table,
                                      std::span<const IndependentRows> rows) {
    const auto fail = [&](std::string message) {
        return Result<CrTable>(std::vector<Diagnostic>{blocking(layout, "FMT.CR.TAIL", std::move(message))});
    };
    const std::vector<registry::ChildTableSpec> children = independent_children(layout);
    const registry::ElementSpec parent{"", 0, 1, {}, children, {}};
    std::vector<NestedTable> tables;
    std::vector<MemBlock>    none;
    TailReader tail(layout.elements, table.table_state);
    if (!tail.read(parent, tables, none) || !tail.exhausted()) return fail("the table-level state: " + tail.error());
    if (rows.size() != tables.size()) return fail("the table-level state holds a different number of slots");
    std::size_t c = 0;
    for (std::size_t s = 0; s < layout.slots.size(); ++s) {
        if (layout.slots[s].role != registry::SlotRole::Independent) continue;
        const registry::ElementSpec& spec = layout.elements[children[c].element];
        if (!spec.children.empty() || !spec.blocks.empty()) return fail("a pooled slot's element has a tail");
        NestedTable& whole = tables[c];
        whole.rows.clear();
        for (const std::vector<model::FieldValue>& values : rows[c]) {
            if (values.size() != spec.fields.size()) return fail("a pooled row holds the wrong number of fields");
            Nested& row = whole.rows.emplace_back();
            row.owned.assign(spec.size, 0);
            for (std::size_t f = 0; f < values.size(); ++f) {
                if (!encode_field(spec.fields[f], values[f], row.owned.data() + spec.fields[f].byte_offset)) {
                    return fail("pooled field '" + std::string(spec.fields[f].name) + "' holds a value of the wrong kind");
                }
            }
        }
        // Every stock pool is dense (capacity == count), in the descriptor the file carries and in
        // the capacity the author writes.
        whole.desc.count = whole.rows.size();
        whole.desc.capacity = whole.rows.size();
        table.slots[s].capacity = whole.rows.size();
        ++c;
    }
    table.table_state.clear();
    TailWriter(layout.elements, table.table_state).write(parent, tables, {});
    return Result<CrTable>(std::move(table));
}

}  // namespace echo::codecs
