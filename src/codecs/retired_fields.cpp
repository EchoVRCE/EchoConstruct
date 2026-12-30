#include <echo/codecs/retired_fields.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

#include <codec_bytes/rad_table.hpp>

namespace echo::codecs {

namespace {

using codec_bytes::RadTableDesc;
using ValueKind = registry::ValueKind;
using Fields = std::vector<std::pair<FieldId, model::FieldValue>>;

// CAmbientSoundCRWin10's record before AMBSOUND (presentation_layouts.cpp at eaea4fcc): the four
// SSplineData descriptors carried as 56-byte Bytes fields, then two U64 words over degree|form and
// rtpcname|pad114. Each now maps to whatever the current record holds at the same offset.
struct RetiredField {
    FieldId   id;
    ValueKind kind;
    u32       byte_offset;
};
constexpr RetiredField kAmbientSoundRetired[] = {
    {FieldId{23}, ValueKind::Bytes, 0x0028}, {FieldId{24}, ValueKind::Bytes, 0x0060},
    {FieldId{25}, ValueKind::Bytes, 0x0098}, {FieldId{26}, ValueKind::Bytes, 0x00d0},
    {FieldId{27}, ValueKind::U64, 0x0108},   {FieldId{28}, ValueKind::U64, 0x0110},
};
constexpr u32 kDescSize = 56;

model::FieldValue u32_value(u32 v) { return {ValueKind::U32, v}; }
model::FieldValue u64_value(u64 v) { return {ValueKind::U64, v}; }

const model::FieldValue* held(const Fields& fields, FieldId id) {
    for (const auto& [fid, value] : fields) {
        if (fid == id) return &value;
    }
    return nullptr;
}

const registry::FieldSpec* u32_field_at(const registry::ElementSpec& record, u32 offset) {
    for (const registry::FieldSpec& f : record.fields) {
        if (f.byte_offset == offset && f.kind == ValueKind::U32 && f.byte_size == 4) return &f;
    }
    return nullptr;
}

// The tail values a carried descriptor becomes, or nullopt when the encoder, which re-derives the
// descriptor from those values, would not write these 56 bytes back. An empty table is the only kind
// the old record could hold: it carried no payload for a row to come from.
std::optional<RadTableDesc> empty_table(const std::vector<u8>& bytes, u32 element_size) {
    if (bytes.size() != kDescSize) return std::nullopt;
    codec_bytes::ByteReader reader(bytes);
    const RadTableDesc desc = codec_bytes::read_desc(reader);
    if (reader.failed() || desc.p_data != 0 || desc.p_allocator != 0 || desc.count != 0
        || desc.size != static_cast<u64>(element_size) * desc.capacity) {
        return std::nullopt;
    }
    return desc;
}

}  // namespace

FieldUpgrade upgrade_retired_fields(model::ComponentInstance& comp) {
    static const CsNameHash kAmbientSound = system_of_type("CAmbientSoundCRWin10");
    if (comp.system != kAmbientSound) return FieldUpgrade::None;
    const auto is_retired = [](FieldId id) {
        return std::any_of(std::begin(kAmbientSoundRetired), std::end(kAmbientSoundRetired),
                           [&](const RetiredField& r) { return r.id == id; });
    };
    if (std::none_of(comp.fields.begin(), comp.fields.end(), [&](const auto& f) { return is_retired(f.first); })) {
        return FieldUpgrade::None;
    }
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    if (layout == nullptr || layout->record == nullptr) return FieldUpgrade::Unmappable;
    const registry::ElementSpec& record = *layout->record;
    if (!record.blocks.empty()) return FieldUpgrade::Unmappable;

    std::vector<const model::FieldValue*> old;
    for (const RetiredField& r : kAmbientSoundRetired) {
        const model::FieldValue* value = held(comp.fields, r.id);
        if (value == nullptr || value->kind != r.kind) return FieldUpgrade::Unmappable;
        old.push_back(value);
    }

    Fields added;
    for (std::size_t i = 0; i < std::size(kAmbientSoundRetired); ++i) {
        if (kAmbientSoundRetired[i].kind != ValueKind::U64) continue;
        const u64* word = std::get_if<u64>(&old[i]->v);
        const registry::FieldSpec* low = u32_field_at(record, kAmbientSoundRetired[i].byte_offset);
        const registry::FieldSpec* high = u32_field_at(record, kAmbientSoundRetired[i].byte_offset + 4);
        if (word == nullptr || low == nullptr || high == nullptr) return FieldUpgrade::Unmappable;
        added.emplace_back(low->id, u32_value(static_cast<u32>(*word)));
        added.emplace_back(high->id, u32_value(static_cast<u32>(*word >> 32)));
    }

    // Every carried descriptor must land on a current table, or its bytes would be dropped.
    const auto carried_tables = std::count_if(std::begin(kAmbientSoundRetired), std::end(kAmbientSoundRetired),
                                              [](const RetiredField& r) { return r.kind == ValueKind::Bytes; });
    if (record.children.size() != static_cast<std::size_t>(carried_tables)) return FieldUpgrade::Unmappable;
    u32 next = static_cast<u32>(registry::kFieldNestedBase);
    for (const registry::ChildTableSpec& child : record.children) {
        std::optional<RadTableDesc> desc;
        for (std::size_t i = 0; i < std::size(kAmbientSoundRetired); ++i) {
            const auto* bytes = std::get_if<std::vector<u8>>(&old[i]->v);
            if (bytes != nullptr && kAmbientSoundRetired[i].byte_offset == child.desc_offset) {
                desc = empty_table(*bytes, layout->elements[child.element].size);
            }
        }
        if (!desc) return FieldUpgrade::Unmappable;
        added.emplace_back(FieldId{next++}, u32_value(0));
        added.emplace_back(FieldId{next++}, u64_value(desc->capacity));
        added.emplace_back(FieldId{next++}, u64_value(desc->grow_chunk));
        added.emplace_back(FieldId{next++}, u32_value(desc->alignment));
        added.emplace_back(FieldId{next++}, u32_value(desc->flags));
    }
    for (const auto& [id, value] : added) {
        if (held(comp.fields, id) != nullptr) return FieldUpgrade::Unmappable;
    }

    std::erase_if(comp.fields, [&](const auto& f) { return is_retired(f.first); });
    comp.fields.insert(comp.fields.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
    std::stable_sort(comp.fields.begin(), comp.fields.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return FieldUpgrade::Upgraded;
}

}  // namespace echo::codecs
