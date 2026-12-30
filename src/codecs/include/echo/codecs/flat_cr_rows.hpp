#pragma once

// A CR file whose rows head no child tables: the rows descriptor, then count rows of size / capacity bytes,
// and nothing after. CR15BodyCR (312 B rows) and CR15NetPlayerEquipmentCR (64 B rows) have this shape on every
// stock instance (F16 C0b, gate G3). Rows are carried as bytes past the common 32-byte head, because no field
// past the head has a confirmed role; key_space_classify.hpp gives each word its editing role.

#include <span>
#include <string_view>
#include <vector>

#include <echo/codecs/cosmetic_displays.hpp>

namespace echo::codecs {

struct FlatCrFile {
    CrTableState         rows_table;
    std::size_t          row_size{};
    std::vector<std::vector<u8>> rows;   // each row_size bytes, the 32-byte CrRowHead first
};

// Refuses a file whose descriptor breaks the table laws, whose size is not row_size * capacity with row_size a
// multiple of 8 and at least the row head, or which holds bytes after the last row (a row with child tables).
Result<FlatCrFile>      decode_flat_cr_rows(std::span<const u8>);
Result<std::vector<u8>> encode_flat_cr_rows(const FlatCrFile&);

// F16 CUST: every word past the row head, named from the engine's Inspect functions (CHASSIS_RE.md section 2:
// SR15BodyCD::SProperties 0x1a9c4bc, SR15NetPlayerEquipmentCD::SProperties 0x1bacef8). `size` is 4 or 8 bytes.
struct FlatCrWord {
    u32              offset{};
    u32              size{};
    std::string_view name;
    std::string_view role;   // shown by describe; every body word is core
};
// Empty for a type with no named words.
std::span<const FlatCrWord> flat_cr_words(std::string_view type_name) noexcept;
u64                         flat_cr_word(std::span<const u8> row, const FlatCrWord&) noexcept;

// mp_equipment's three gear lists in file order. The equipment slots hold rad_hash of these names (3 of 3 stock rows;
// f16cust_tests checks both the lists and the hashes against the corpus). Empty for another field.
std::span<const std::string_view> equipment_gear_names(std::string_view slot_field) noexcept;

}  // namespace echo::codecs
