#pragma once

// Editing roles for the undecoded u64 words of a CR row, from what the stock values point at (F16 C0b, gate G3,
// from the stock files alone, design §5.3). Every stock row's value at an offset is looked up in the stock key spaces
// (the instance names of each resource type, the row names of each CR type):
//
//   Fixed   some row's value is a key of a skeleton, animation set or animation type (owner: the core structures
//           and bone data stay as they are)
//   Picker  every non-zero value is a key of one type: a picker of that type
//   Raw     anything else, editable raw under Show advanced as "role unknown"
//
// A value that hits a fixed type wins over every other match, so one skeletal row is enough to fix the field.

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::codecs {

inline constexpr std::array<std::string_view, 4> kSkeletalKeyTypes = {
    "CSkeletonResourceWin10", "canimsetresourceWin10", "CAnimationCRWin10", "CCharacterAnimationCRWin10"};

// Keys are 64-bit hashes. Small values (stock CR rows include index-like names) and kNoSymbol are never keys,
// so a count or packed scalar cannot pass for a reference.
constexpr bool is_key_like(u64 value) noexcept { return value > 0xFFFF'FFFFull && value != ~0ull; }

class KeySpaces {
public:
    void add(std::string_view type, u64 key);
    // Type indices holding `key`, in the order first added; empty when no type does.
    std::span<const u32> types_of(u64 key) const;
    std::string_view     type_name(u32 type) const { return types_[type]; }
    std::size_t          key_count() const noexcept { return by_key_.size(); }

private:
    std::vector<std::string>                        types_;
    std::unordered_map<std::string, u32>            index_;
    std::unordered_map<u64, std::vector<u32>>       by_key_;
};

enum class FieldRole : u8 { Fixed, Picker, Raw };
std::string_view field_role_label(FieldRole) noexcept;

struct FieldClass {
    std::size_t offset{};
    FieldRole   role{FieldRole::Raw};
    std::string type;        // the fixed or picker type; empty for Raw
    std::size_t rows{};
    std::size_t nonzero{};
    std::size_t matched{};   // non-zero values that are a key of `type` (Raw: of any type)
};

// One entry per 8-byte word from `first_offset` to the end of the shortest row.
std::vector<FieldClass> classify_key_fields(std::span<const std::span<const u8>> rows, std::size_t first_offset,
                                            const KeySpaces&, std::span<const std::string_view> fixed_types);

}  // namespace echo::codecs
