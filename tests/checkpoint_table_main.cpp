#include <algorithm>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <ui/volume_kinds.hpp>

using namespace echo;
namespace vk = echo::ui::volumes;

namespace {

int g_failures = 0;

void check(bool ok, std::string_view what) {
    std::cout << (ok ? "PASS " : "FAIL ") << what << "\n";
    g_failures += !ok;
}

// A checkpoint table made from nothing: it survives a save, exports, and names one primary row, as every stock table does.
void row_checkpoint_table() {
    const vk::VolumeKind* kind = vk::volume_kind("checkpoint_scratch");
    const Result<model::ComponentInstance> row = kind ? vk::scratch_component(*kind) : Result<model::ComponentInstance>(std::vector<Diagnostic>{});
    const codecs::CrEmitter* emitter = row.has_value() ? codecs::cr_emitter_for_system(row.value().system) : nullptr;
    if (emitter == nullptr) return check(false, "a new checkpoint builds from scratch");
    const Result<codecs::CrTable> empty = codecs::empty_cr_table(*emitter);
    if (!empty.has_value()) return check(false, "an empty checkpoint table");
    model::OpaqueBody saved = codecs::table_meta_to_body(*emitter, empty.value());
    Result<codecs::CrTable> table = codecs::table_meta_from_body(*emitter, saved);
    check(table.has_value(), "the empty table reads back from the project");
    saved.fields.pop_back();
    check(codecs::table_meta_from_body(*emitter, saved).has_value(), "a project saved before the primary checkpoint was stored still opens");
    if (!table.has_value()) return;
    for (u32 slot = 0; slot < 2; ++slot) {
        codecs::ComponentRecord record;
        record.owner         = ActorNameHash{0x100ull + slot};
        record.instance_name = static_cast<Symbol64>(0x200ull + slot);
        record.slot          = slot;
        for (const auto& field : row.value().fields)
            if (field.first != codecs::slot_field() && field.first != codecs::bitmap_bit_field()) record.fields.push_back(field);
        table.value().records.push_back(std::move(record));
    }
    codecs::grow_capacity_to_rows(*emitter, table.value());
    codecs::settle_primary_checkpoint(*emitter, table.value());
    const Result<std::vector<u8>> bytes = codecs::author_cr_table(*emitter, table.value());
    for (const Diagnostic& d : bytes.diagnostics()) std::cout << "  " << d.code << ": " << d.message << "\n";
    if (!bytes.has_value()) return check(false, "two new checkpoints export");
    const Result<codecs::CrTable> back = codecs::decode_cr_table(*emitter, bytes.value());
    if (!back.has_value() || back.value().records.size() != 2) return check(false, "the exported table reads back with 2 rows");
    check(back.value().scalars == std::vector<u64>{0x200}, "the first checkpoint is the primary one");
    const std::optional<FieldId> flags = codecs::record_field_id(emitter->system, "component_flags");
    const auto flags_of = [&](const codecs::ComponentRecord& r) {
        const auto field = std::ranges::find_if(r.fields, [&](const auto& f) { return flags && f.first == *flags; });
        const u32* value = field != r.fields.end() ? std::get_if<u32>(&field->second.v) : nullptr;
        return value ? *value : 0u;
    };
    check(flags_of(back.value().records[0]) == 0x410 && flags_of(back.value().records[1]) == 0x10, "their flags are the stock tables' 0x410 and 0x10");

    // Duplicating the primary checkpoint copies its flag and may keep its name.
    codecs::CrTable         copied = back.value();
    codecs::ComponentRecord copy = copied.records[0];
    copy.owner = ActorNameHash{0x102};
    copy.slot  = 2;
    copied.records.insert(copied.records.begin(), copy);
    codecs::settle_primary_checkpoint(*emitter, copied);
    check(flags_of(copied.records[0]) == 0x10 && flags_of(copied.records[1]) == 0x410, "a duplicated primary checkpoint leaves the original the only primary");
}

}  // namespace

int main(int, char**) {
    row_checkpoint_table();
    return g_failures == 0 ? 0 : 1;
}
