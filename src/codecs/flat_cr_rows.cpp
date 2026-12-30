#include <echo/codecs/flat_cr_rows.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>
#include <codec_bytes/rad_table.hpp>

#include <cstring>
#include <limits>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;
using codec_bytes::RadTableDesc;

template <class T>
Result<T> refuse(std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = "FMT.FLATCR.TABLE";
    d.message = std::move(message);
    d.subject = "flat CR rows";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

}  // namespace

Result<FlatCrFile> decode_flat_cr_rows(std::span<const u8> bytes) {
    ByteReader         r(bytes.data(), bytes.size());
    const RadTableDesc top = codec_bytes::read_desc(r);
    if (r.failed()) return refuse<FlatCrFile>("the file is shorter than a table descriptor");
    if (top.p_data != 0 || top.p_allocator != 0) return refuse<FlatCrFile>("a table pointer is not 0");
    if (top.capacity == 0 || top.capacity > std::numeric_limits<u32>::max() || top.count > top.capacity) {
        return refuse<FlatCrFile>("the row count or capacity is out of range");
    }
    if (top.size % top.capacity != 0) return refuse<FlatCrFile>("the table size is not a whole number of rows");
    const u64 row_size = top.size / top.capacity;
    if (row_size < sizeof(CrRowHead) || row_size % 8 != 0) return refuse<FlatCrFile>("the row size is not a CR row");
    if (r.remaining() / row_size < top.count || r.remaining() != top.count * row_size) {
        return refuse<FlatCrFile>("the file does not end at the last row (rows with child tables are not flat)");
    }
    FlatCrFile file;
    file.rows_table = {top.alignment, top.flags, top.grow_chunk, top.capacity};
    file.row_size = static_cast<std::size_t>(row_size);
    file.rows.resize(static_cast<std::size_t>(top.count));
    for (std::vector<u8>& row : file.rows) row = r.bytes(file.row_size);
    return Result<FlatCrFile>(std::move(file));
}

Result<std::vector<u8>> encode_flat_cr_rows(const FlatCrFile& file) {
    if (file.rows.size() > file.rows_table.capacity) return refuse<std::vector<u8>>("more rows than the table's capacity");
    if (file.row_size < sizeof(CrRowHead) || file.row_size % 8 != 0) return refuse<std::vector<u8>>("the row size is not a CR row");
    for (const std::vector<u8>& row : file.rows) {
        if (row.size() != file.row_size) return refuse<std::vector<u8>>("a row is not row_size bytes");
    }
    RadTableDesc top;
    top.size = file.row_size * file.rows_table.capacity;
    top.alignment = file.rows_table.alignment;
    top.flags = file.rows_table.flags;
    top.grow_chunk = file.rows_table.grow_chunk;
    top.capacity = file.rows_table.capacity;
    top.count = file.rows.size();
    ByteWriter w;
    codec_bytes::write_desc(w, top);
    for (const std::vector<u8>& row : file.rows) w.raw(row);
    return Result<std::vector<u8>>(w.take());
}

namespace {

constexpr FlatCrWord kBodyWords[] = {
    {24, 4, "flags", "core: the base flags plus Primary (0x10 on 9 of 12 rows; the bit is inferred)"},
    {32, 8, "animcomponentname", "core: the animation component this body binds"},
    {40, 8, "rootikanim.name", "core: clip"},             {48, 8, "rootikanim.animset", "core: animation set"},
    {56, 8, "neutralanim.name", "core: clip"},            {64, 8, "neutralanim.animset", "core: animation set"},
    {72, 8, "restneutralanim.name", "core: clip"},        {80, 8, "restneutralanim.animset", "core: animation set"},
    {88, 8, "restfd45anim.name", "core: clip"},           {96, 8, "restfd45anim.animset", "core: animation set"},
    {104, 8, "restfd90anim.name", "core: clip"},          {112, 8, "restfd90anim.animset", "core: animation set"},
    {120, 8, "restbk45anim.name", "core: clip"},          {128, 8, "restbk45anim.animset", "core: animation set"},
    {136, 8, "restbk90anim.name", "core: clip"},          {144, 8, "restbk90anim.animset", "core: animation set"},
    {152, 8, "restlt45anim.name", "core: clip"},          {160, 8, "restlt45anim.animset", "core: animation set"},
    {168, 8, "restlt90anim.name", "core: clip"},          {176, 8, "restlt90anim.animset", "core: animation set"},
    {184, 8, "restrt45anim.name", "core: clip"},          {192, 8, "restrt45anim.animset", "core: animation set"},
    {200, 8, "restrt90anim.name", "core: clip"},          {208, 8, "restrt90anim.animset", "core: animation set"},
    {216, 8, "minpitchanim.name", "core: clip"},          {224, 8, "minpitchanim.animset", "core: animation set"},
    {232, 8, "maxpitchanim.name", "core: clip"},          {240, 8, "maxpitchanim.animset", "core: animation set"},
    {248, 8, "minyawanim.name", "core: clip"},            {256, 8, "minyawanim.animset", "core: animation set"},
    {264, 8, "maxyawanim.name", "core: clip"},            {272, 8, "maxyawanim.animset", "core: animation set"},
    {280, 8, "minrollanim.name", "core: clip"},           {288, 8, "minrollanim.animset", "core: animation set"},
    {296, 8, "maxrollanim.name", "core: clip"},           {304, 8, "maxrollanim.animset", "core: animation set"},
};

constexpr FlatCrWord kEquipmentWords[] = {
    {32, 8, "weaponslot", "gear: mp_equipment weapons"},
    {40, 8, "abilityslot", "gear: mp_equipment tactical mods"},
    {48, 8, "grenadeslot", "gear: mp_equipment ordnances"},
    {56, 8, "weaponarm", "the arm the weapon is held in (1 on every stock row)"},
};

constexpr std::string_view kWeapons[] = {"assault", "blaster", "scout", "rocket"};
constexpr std::string_view kOrdnances[] = {"det", "stun", "arc", "burst"};
constexpr std::string_view kTacticalMods[] = {"heal", "sensor", "shield", "wraith"};

}  // namespace

std::span<const FlatCrWord> flat_cr_words(std::string_view type_name) noexcept {
    if (type_name == "CR15BodyCRWin10") return kBodyWords;
    if (type_name == "CR15NetPlayerEquipmentCRWin10") return kEquipmentWords;
    return {};
}

u64 flat_cr_word(std::span<const u8> row, const FlatCrWord& word) noexcept {
    u64 v = 0;
    if (word.offset + word.size <= row.size()) std::memcpy(&v, row.data() + word.offset, word.size);
    return v;
}

std::span<const std::string_view> equipment_gear_names(std::string_view slot_field) noexcept {
    if (slot_field == "weaponslot") return kWeapons;
    if (slot_field == "abilityslot") return kTacticalMods;
    if (slot_field == "grenadeslot") return kOrdnances;
    return {};
}

}  // namespace echo::codecs
