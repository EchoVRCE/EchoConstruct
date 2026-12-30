#include <echo/codecs/cosmetic_displays.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>
#include <codec_bytes/rad_table.hpp>

#include <bit>
#include <cstring>
#include <limits>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;
using codec_bytes::RadTableDesc;

constexpr u64 kCustomizationRowSize = 128;
constexpr u64 kHeraldryRowSize = 112;
constexpr u64 kCustomizationSubject = 0;
constexpr u64 kHeraldrySubject = 1;

bool g_swap_bracers = false;
bool g_ignore_slot_edits = false;
bool g_ignore_customization_edits = false;

template <class T>
Result<T> refuse(u64 subject, std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = subject == kCustomizationSubject ? "CR15NetCustomizationCR" : "CR15HeraldryCR";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

// The laws every stock descriptor keeps; a file that breaks one is not a file this codec models.
std::string desc_law(const RadTableDesc& d, u64 entry_size) {
    if (d.p_data != 0 || d.p_allocator != 0) return "a table pointer is not 0";
    if (d.capacity > std::numeric_limits<u32>::max()) return "a table's capacity is past 2^32";
    if (d.size != entry_size * d.capacity) return "a table's size is not its entry size times its capacity";
    if (d.count > d.capacity) return "a table holds more rows than its capacity";
    if (d.alignment > 8) return "a table asks for an alignment past 8, which would pad its rows";
    return {};
}

CrTableState state_of(const RadTableDesc& d) { return {d.alignment, d.flags, d.grow_chunk, d.capacity}; }

RadTableDesc desc_of(const CrTableState& s, u64 entry_size, u64 count) {
    RadTableDesc d;
    d.size = entry_size * s.capacity;
    d.alignment = s.alignment;
    d.flags = s.flags;
    d.grow_chunk = s.grow_chunk;
    d.capacity = s.capacity;
    d.count = count;
    return d;
}

template <class T>
Result<T> walk_refusal(u64 subject, const ByteReader& r, std::size_t total) {
    if (r.failed()) return refuse<T>(subject, "FMT.COSMETIC.WALK", "the walk failed at byte " + std::to_string(r.position()) + ": " + r.error());
    return refuse<T>(subject, "FMT.COSMETIC.CLOSURE", "the walk ended at byte " + std::to_string(r.position()) + " of " + std::to_string(total));
}

}  // namespace

std::string_view heraldry_part_label(std::size_t part) noexcept {
    static constexpr std::string_view kLabels[kHeraldryParts] = {"Name text", "Decal", "Number", "Pattern",
                                                                 "Mask",      "Border", "Title", "Pip"};
    return part < kHeraldryParts ? kLabels[part] : std::string_view{};
}

Result<CustomizationFile> decode_customization_cr(std::span<const u8> bytes) {
    ByteReader         r(bytes.data(), bytes.size());
    const RadTableDesc top = codec_bytes::read_desc(r);
    if (r.failed()) return walk_refusal<CustomizationFile>(kCustomizationSubject, r, bytes.size());
    if (const std::string law = desc_law(top, kCustomizationRowSize); !law.empty()) {
        return refuse<CustomizationFile>(kCustomizationSubject, "FMT.COSMETIC.TABLE", "rows: " + law);
    }
    if (top.count > r.remaining() / kCustomizationRowSize) {
        return refuse<CustomizationFile>(kCustomizationSubject, "FMT.COSMETIC.TABLE", "the row count runs past the end of the file");
    }
    CustomizationFile file;
    file.rows_table = state_of(top);
    file.rows.resize(static_cast<std::size_t>(top.count));
    std::vector<u64> slot_counts;
    slot_counts.reserve(file.rows.size());
    for (CustomizationRow& row : file.rows) {
        row.head = r.read<CrRowHead>();
        row.body_model = r.read<u64>();
        row.left_bracer_model = r.read<u64>();
        row.right_bracer_model = r.read<u64>();
        row.backpack_model = r.read<u64>();
        row.priority = static_cast<i32>(r.read<u32>());
        row.model_load_time = r.read<f32>();
        const RadTableDesc slots = codec_bytes::read_desc(r);
        if (r.failed()) return walk_refusal<CustomizationFile>(kCustomizationSubject, r, bytes.size());
        if (const std::string law = desc_law(slots, sizeof(CosmeticSlot)); !law.empty()) {
            return refuse<CustomizationFile>(kCustomizationSubject, "FMT.COSMETIC.TABLE", "slots: " + law);
        }
        row.slot_table = state_of(slots);
        slot_counts.push_back(slots.count);
    }
    for (std::size_t i = 0; i < file.rows.size(); ++i) {
        if (slot_counts[i] > r.remaining() / sizeof(CosmeticSlot)) {
            return refuse<CustomizationFile>(kCustomizationSubject, "FMT.COSMETIC.TABLE",
                                             "row " + std::to_string(i) + "'s slot count runs past the end of the file");
        }
        std::vector<CosmeticSlot>& slots = file.rows[i].slots;
        slots.resize(static_cast<std::size_t>(slot_counts[i]));
        if (slots.empty()) continue;
        const std::size_t span = slots.size() * sizeof(CosmeticSlot);
        std::memcpy(slots.data(), r.view(r.position(), span).data(), span);
        r.skip(span);
    }
    if (r.failed() || r.remaining() != 0) return walk_refusal<CustomizationFile>(kCustomizationSubject, r, bytes.size());
    return Result<CustomizationFile>(std::move(file));
}

Result<std::vector<u8>> encode_customization_cr(const CustomizationFile& file) {
    if (file.rows.size() > file.rows_table.capacity) {
        return refuse<std::vector<u8>>(kCustomizationSubject, "FMT.COSMETIC.TABLE", "more rows than the table's capacity");
    }
    for (const CustomizationRow& row : file.rows) {
        if (row.slots.size() > row.slot_table.capacity) {
            return refuse<std::vector<u8>>(kCustomizationSubject, "FMT.COSMETIC.TABLE", "a row holds more slots than its table's capacity");
        }
    }
    ByteWriter w;
    codec_bytes::write_desc(w, desc_of(file.rows_table, kCustomizationRowSize, file.rows.size()));
    for (const CustomizationRow& row : file.rows) {
        w.put(row.head);
        w.u64(row.body_model);
        w.u64(g_swap_bracers ? row.right_bracer_model : row.left_bracer_model);
        w.u64(g_swap_bracers ? row.left_bracer_model : row.right_bracer_model);
        w.u64(row.backpack_model);
        w.u32(static_cast<u32>(row.priority));
        w.f32(row.model_load_time);
        codec_bytes::write_desc(w, desc_of(row.slot_table, sizeof(CosmeticSlot), row.slots.size()));
    }
    for (const CustomizationRow& row : file.rows) {
        for (const CosmeticSlot& slot : row.slots) w.put(slot);
    }
    const auto out = w.bytes();
    return Result<std::vector<u8>>(std::vector<u8>(out.begin(), out.end()));
}

Result<HeraldryFile> decode_heraldry_cr(std::span<const u8> bytes) {
    ByteReader         r(bytes.data(), bytes.size());
    const RadTableDesc top = codec_bytes::read_desc(r);
    if (r.failed()) return walk_refusal<HeraldryFile>(kHeraldrySubject, r, bytes.size());
    if (const std::string law = desc_law(top, kHeraldryRowSize); !law.empty()) {
        return refuse<HeraldryFile>(kHeraldrySubject, "FMT.COSMETIC.TABLE", "rows: " + law);
    }
    if (top.count > r.remaining() / kHeraldryRowSize) {
        return refuse<HeraldryFile>(kHeraldrySubject, "FMT.COSMETIC.TABLE", "the row count runs past the end of the file");
    }
    HeraldryFile file;
    file.rows_table = state_of(top);
    file.rows.resize(static_cast<std::size_t>(top.count));
    for (HeraldryRow& row : file.rows) row = r.read<HeraldryRow>();
    if (r.failed() || r.remaining() != 0) return walk_refusal<HeraldryFile>(kHeraldrySubject, r, bytes.size());
    return Result<HeraldryFile>(std::move(file));
}

Result<std::vector<u8>> encode_heraldry_cr(const HeraldryFile& file) {
    if (file.rows.size() > file.rows_table.capacity) {
        return refuse<std::vector<u8>>(kHeraldrySubject, "FMT.COSMETIC.TABLE", "more rows than the table's capacity");
    }
    ByteWriter w;
    codec_bytes::write_desc(w, desc_of(file.rows_table, kHeraldryRowSize, file.rows.size()));
    for (const HeraldryRow& row : file.rows) w.put(row);
    const auto out = w.bytes();
    return Result<std::vector<u8>>(std::vector<u8>(out.begin(), out.end()));
}

std::vector<u8> encode_slot_default_edits(std::span<const SlotDefaultEdit> edits) {
    ByteWriter w;
    w.u32(static_cast<u32>(edits.size()));
    for (const SlotDefaultEdit& e : edits) {
        w.u64(e.slot);
        w.u64(e.item);
    }
    const auto out = w.bytes();
    return std::vector<u8>(out.begin(), out.end());
}

std::optional<std::vector<SlotDefaultEdit>> decode_slot_default_edits(std::span<const u8> bytes) {
    u32 count = 0;
    if (bytes.size() < sizeof count) return std::nullopt;
    std::memcpy(&count, bytes.data(), sizeof count);
    if (bytes.size() != sizeof count + std::size_t{count} * sizeof(SlotDefaultEdit)) return std::nullopt;
    std::vector<SlotDefaultEdit> edits(count);
    if (count != 0) std::memcpy(edits.data(), bytes.data() + sizeof count, edits.size() * sizeof(SlotDefaultEdit));
    return edits;
}

void apply_slot_default_edits(CustomizationFile& file, const SlotDefaultEdits& edits, std::size_t* applied) {
    std::size_t changed = 0;
    for (CustomizationRow& row : file.rows) {
        const auto found = edits.find(row.head.actornodeid);
        if (found == edits.end() || g_ignore_slot_edits) continue;
        for (const SlotDefaultEdit& edit : found->second) {
            for (CosmeticSlot& slot : row.slots) {
                if (slot.slot != edit.slot || slot.default_item == edit.item) continue;
                slot.default_item = edit.item;
                ++changed;
            }
        }
    }
    if (applied) *applied = changed;
}

std::string_view customization_field_name(CustomizationField field) noexcept {
    switch (field) {
    case CustomizationField::ChassisModel: return "chassismodel";
    case CustomizationField::LeftBracerModel: return "lbracermodel";
    case CustomizationField::RightBracerModel: return "rbracermodel";
    case CustomizationField::BoosterModel: return "boostermodel";
    case CustomizationField::Priority: return "priority";
    case CustomizationField::ModelLoadTime: return "modelloadtime";
    }
    return {};
}

bool customization_field_is_model(CustomizationField field) noexcept { return field <= CustomizationField::BoosterModel; }

u64 priority_bits(i32 priority) noexcept { return static_cast<u32>(priority); }

u64 load_time_bits(f32 seconds) noexcept { return std::bit_cast<u32>(seconds); }

u64 customization_field_bits(const CustomizationRow& row, CustomizationField field) noexcept {
    switch (field) {
    case CustomizationField::ChassisModel: return row.body_model;
    case CustomizationField::LeftBracerModel: return row.left_bracer_model;
    case CustomizationField::RightBracerModel: return row.right_bracer_model;
    case CustomizationField::BoosterModel: return row.backpack_model;
    case CustomizationField::Priority: return priority_bits(row.priority);
    case CustomizationField::ModelLoadTime: return load_time_bits(row.model_load_time);
    }
    return 0;
}

void set_customization_field_bits(CustomizationRow& row, CustomizationField field, u64 bits) noexcept {
    switch (field) {
    case CustomizationField::ChassisModel: row.body_model = bits; break;
    case CustomizationField::LeftBracerModel: row.left_bracer_model = bits; break;
    case CustomizationField::RightBracerModel: row.right_bracer_model = bits; break;
    case CustomizationField::BoosterModel: row.backpack_model = bits; break;
    case CustomizationField::Priority: row.priority = static_cast<i32>(static_cast<u32>(bits)); break;
    case CustomizationField::ModelLoadTime: row.model_load_time = std::bit_cast<f32>(static_cast<u32>(bits)); break;
    }
}

std::vector<u8> encode_customization_edits(std::span<const CustomizationEdit> edits) {
    ByteWriter w;
    w.u32(static_cast<u32>(edits.size()));
    for (const CustomizationEdit& e : edits) {
        w.u32(static_cast<u32>(e.field));
        w.u64(e.bits);
    }
    const auto out = w.bytes();
    return {out.begin(), out.end()};
}

std::optional<std::vector<CustomizationEdit>> decode_customization_edits(std::span<const u8> bytes) {
    constexpr std::size_t kEntry = sizeof(u32) + sizeof(u64);
    u32 count = 0;
    if (bytes.size() < sizeof count) return std::nullopt;
    std::memcpy(&count, bytes.data(), sizeof count);
    if (count > kCustomizationFieldCount || bytes.size() != sizeof count + count * kEntry) return std::nullopt;
    std::vector<CustomizationEdit> edits(count);
    for (u32 i = 0; i < count; ++i) {
        const u8* at = bytes.data() + sizeof count + i * kEntry;
        u32 field = 0;
        std::memcpy(&field, at, sizeof field);
        if (field >= kCustomizationFieldCount) return std::nullopt;
        edits[i].field = static_cast<CustomizationField>(field);
        std::memcpy(&edits[i].bits, at + sizeof field, sizeof edits[i].bits);
    }
    return edits;
}

void apply_customization_edits(CustomizationFile& file, const CustomizationEdits& edits, std::size_t* applied) {
    std::size_t changed = 0;
    for (CustomizationRow& row : file.rows) {
        const auto found = edits.find(row.head.actornodeid);
        if (found == edits.end() || g_ignore_customization_edits) continue;
        for (const CustomizationEdit& edit : found->second) {
            if (customization_field_bits(row, edit.field) == edit.bits) continue;
            set_customization_field_bits(row, edit.field, edit.bits);
            ++changed;
        }
    }
    if (applied) *applied = changed;
}

void set_customization_swap_bracers_for_test(bool on) noexcept { g_swap_bracers = on; }
void set_slot_edits_ignored_for_test(bool on) noexcept { g_ignore_slot_edits = on; }
void set_customization_edits_ignored_for_test(bool on) noexcept { g_ignore_customization_edits = on; }

}  // namespace echo::codecs
