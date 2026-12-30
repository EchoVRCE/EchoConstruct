#pragma once

// CR15NetRewardItemCR, the cosmetics catalog: one row per item (664 bytes), each row heading two child
// tables. Root carries the only stock file. F16 C0a (gate G1): the full decode/encode, so new rows and
// child-row edits can be authored from the model rather than patched into carried bytes.
//
// On disk: the rows descriptor, the rows, then each row's child payloads in row order, `textures` before
// `colortargets`. A payload aligns to max(descriptor alignment, element alignment) only when its table is
// non-empty (rad_table.hpp LAW D2); aligning empty tables too adds 88 bytes to the stock file.
//
// What the stock data shows (tests/reward_items_main.cpp checks each on the stock file):
//   name == id on every row, and id == rad_hash(id_text)
//   reward lists  five inline 24-byte entries of three words, never table descriptors. Word 0 is kNoSymbol on
//                 every row; words 1 and 2 are set together or not at all; word 1 is distinct on every use,
//                 word 2 is shared. No word is a catalog id or a type hash; roles open (gate G2)
//   colortargets  (target, f32); 248 of 250 values lie in [0, 1]
//   title words   printable ASCII or NUL on every row, but not established as text; carried as stored

#include <array>
#include <span>
#include <string_view>
#include <vector>

#include <echo/codecs/cosmetic_displays.hpp>

namespace echo::codecs {

inline constexpr std::size_t kRewardItemRowSize = 664;
inline constexpr std::size_t kRewardTextLength = 64;
inline constexpr std::size_t kRewardListCount = 5;
inline constexpr std::size_t kRewardListLength = 3;

struct RewardPosition {
    f32 x{};
    f32 y{};
};

// The row's fixed fields, +0 to +432, in disk order.
struct RewardItemHead {
    CrRowHead                          row;   // row.name is the instance name and equals `id`
    u64                                id{};
    std::array<char, kRewardTextLength> id_text{};
    u64                                type{};
    u64                                rarity{};
    u64                                previewtypeoverride{};
    u64                                icontexture{};
    u64                                materialscheme{};
    u64                                basematerialrift{};
    u64                                basematerialquest{};
    u64                                basematerialquestfp{};
    std::array<char, kRewardTextLength> displayname{};
    std::array<char, kRewardTextLength> description{};
    u32                                fanfare2d{};
    u32                                fanfare3d{};
    u16                                alignment{};
    u16                                loopcount{};
    u16                                fps{};
    u16                                pad310{};
    u32                                pad312{};
    f32                                rate{};
    u64                                texture{};
    std::array<u64, 8>                 title{};
    u64                                overridetarget{};
    RewardPosition                     decalposition;
    RewardPosition                     nametagposition;
    RewardPosition                     medalposition;
    RewardPosition                     titleposition;
};
static_assert(sizeof(RewardItemHead) == 432);

// 12 bytes on disk, 4-aligned; the struct is 16 in memory, so the codec writes it field by field.
struct RewardColorTarget {
    u64 target{};
    f32 value{};
};

using RewardList = std::array<u64, kRewardListLength>;

struct RewardItem {
    RewardItemHead                            head;
    CrTableState                              textures_table;
    std::vector<u64>                          textures;
    CrTableState                              colortargets_table;
    std::vector<RewardColorTarget>            colortargets;
    std::array<RewardList, kRewardListCount>  lists{};   // in reward_list_label order
};

struct RewardItemFile {
    CrTableState            rows_table;
    std::vector<RewardItem> items;
};

// "previews", "rewardsfirstperson", "rewardsfirstpersonsecondary", "rewards", "rewardssecondary".
std::string_view reward_list_label(std::size_t list) noexcept;

// The text of a fixed 64-byte field up to its first NUL.
std::string_view reward_text(const std::array<char, kRewardTextLength>&) noexcept;

Result<RewardItemFile>  decode_reward_items(std::span<const u8>);
Result<std::vector<u8>> encode_reward_items(const RewardItemFile&);

// Must-fail levers for reward_items_tests. Production never sets them.
// The encoder drops the first word of every reward list (the rest shift up, the last becomes kNoSymbol).
void set_reward_items_drop_list_entry_for_test(bool) noexcept;
// The encoder aligns every child payload, empty or not (breaks LAW D2).
void set_reward_items_align_empty_for_test(bool) noexcept;

}  // namespace echo::codecs
