#pragma once
// The NEVRRES1 resource set: the format nevr reads (nevr sdk/include/nevr/resource_set.h) and its levelpack tool
// validates (tools/cmd/levelpack/set.go validateSet). This writer is the editor's producer of the `set` member of
// a .nevrmap (CDN_DESIGN 4.4): records sorted by (type, name), packed into zstd frames by the anchored chunk rule
// (nevrmap::record_closes_chunk), so re-exporting an unchanged map gives byte-identical frames and a changed record
// moves frames only up to the next anchor-closed chunk. It never writes an override table.
#include <cstdint>
#include <span>
#include <vector>
#include <echo_contracts.hpp>

namespace echo::nevrmap {

// Mirrored from nevr's resource_set.h.
inline constexpr std::uint32_t kSetHeaderBytes = 48;
inline constexpr std::uint32_t kSetRecordBytes = 0x20;
inline constexpr std::uint32_t kSetChunkBytes = 0x10;
inline constexpr std::uint32_t kSetOverrideBytes = 0x18;
inline constexpr std::uint32_t kBlockLimit = 0x80000;
inline constexpr std::uint32_t kMaxAlignment = 0x1000;
inline constexpr std::uint32_t kZstdMagic = 0xFD2FB528u;
// Every set offset is a u32 and nevr adds the set's own offset to it: 64 MiB stays free below 4 GiB.
inline constexpr std::uint64_t kMaxSetBytes = 0xFFFFFFFFull - (64ull << 20);
// nevr refuses a piece over 128 MiB, and a record over kBlockLimit is a frame and so a piece of its own.
inline constexpr std::uint64_t kMaxRecordBytes = 128ull << 20;

struct SetRecord {
    u64                 type{}, name{};
    std::span<const u8> bytes;
    u32                 alignment{16};
};

// Refusals carry "NEVRRES.<reason>"; the reasons of validate_nevrres are validateSet's tokens upper-cased.
Result<std::vector<u8>> write_nevrres(std::span<const SetRecord>);
// The rules nevr_resource_set::Parse checks, plus: a .nevrmap set has no overrides (R2).
Status validate_nevrres(std::span<const u8>);

// The frames of a set validate_nevrres passed, in file order; E2's piece cuts and the frame-stability tests use them.
struct SetFrame {
    u64 offset{}, size{};
};
std::vector<SetFrame> nevrres_frames(std::span<const u8> set);

namespace detail {
// Test mutants of the .nevrmap writer (tests/cdn/e1.cmake must-fails).
// The recipe mutants (E1 Rev 3): UncheckedPayload skips the block check of a recipe's carried bytes, UncheckedAuthored
// that of a row shipped as authored, NoRecipe builds no recipe, RekeyDropEdit drops a rekey recipe's last edit,
// UncheckedStructure ships an over-cap duplicate as authored without keeps_stock_structure.
enum class WriterMutant : u8 {
    None, ShipsStock, InputOrder, NoPlatform, QuestNoSuffix, UncheckedPayload, UncheckedAuthored, NoRecipe, RekeyDropEdit, UncheckedStructure
};
void         set_writer_mutant(WriterMutant) noexcept;
WriterMutant writer_mutant() noexcept;
}  // namespace detail

}  // namespace echo::nevrmap
