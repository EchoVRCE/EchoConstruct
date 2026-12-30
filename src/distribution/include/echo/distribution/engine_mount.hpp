#pragma once

// ★★★ THE ENGINE-FACING CONTAINER. Everything else this project writes is OUR format; this is the
//     game's, and the difference is the whole point of the module.
//
//     `write_package` emits `ECHOPKG1`, which its own header comment states is "a format with
//     exactly one writer and no reader" -- nothing in the engine can load it. The loader mounts
//     `<dataroot>/<platform>/manifests/%016llx` plus `packages/%016llx_0` and refuses when either is
//     missing, so until this file existed the in-engine ladder had no artifact to fly and pruned
//     back to its own control.
//
// ★★ EVERY FIELD IS DERIVED FROM THE ARTIFACTS WE ACTUALLY EMIT. A manifest copied from stock and
//    patched would misdescribe our bytes -- our re-baked CBVH is 10,655,536 B against stock's
//    11,931,472 B, so a carried-over `size` sends the engine at a span that is not there. Sizes,
//    offsets, frame boundaries and the frame table are all computed from the package in hand.
//
// ★ THE FORMAT WAS MEASURED, NOT INHERITED. It was read out of the stock manifest at
//   `_data/5932408047/rad15/win10/manifests/48037dc70b0ecab2` (69,712 resources, 10,326 frames,
//   3 package parts), and where the corpus's own documentation disagreed with those bytes the bytes
//   won -- see engine_mount.cpp for the three places that happened.

#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

// Declared rather than included: modules that include this header need not list `platform`.
namespace echo::platform {
enum class Platform : u8;
}

namespace echo::dist {

// The engine's 32-byte addressing record. Field offsets are +0x00/+0x08/+0x10/+0x14/+0x18/+0x1C.
struct ResourceIndexEntry {
    u64 type_hash{};
    u64 resource_hash{};
    u32 frame_index{};      // index into the frame table
    u32 offset{};           // byte offset WITHIN the decompressed frame
    u32 size{};             // the resource's byte length
    u32 package_index{};
};

// 16 bytes. `cumulative_offset` is a running byte offset within its own package part, so the part
// file is exactly the concatenation of its frames.
struct FrameEntry {
    u32 package_path_index{};
    u32 cumulative_offset{};
    u32 compressed_size{};
    u32 decompressed_size{};
};

// The decompressed manifest payload. The extended-info table is not held: it is 1:1 with `resources`
// on (type_hash, resource_hash) and its 24 trailing bytes are zero in all 69,712 stock entries, so
// it is DERIVED on write and CHECKED on read -- a stock file that broke either property would be
// refused rather than silently re-emitted wrong.
struct Manifest {
    // ★ payload+0 IS TWO u32s, NOT ONE u64, and the second one is load-bearing. `package_count` is
    //   the loop bound for opening `packages/<H>_%u`; `block_size` is what the engine's mount guard
    //   compares -- `if (block_size > 0x80000) error("larger block size (%u) than what we were
    //   initialized with %u")`. Reading the pair as a u64 makes the boot manifest report a
    //   package_count of 0x0008000000000001 instead of 1 with a 0x80000 block size.
    u32                             package_count{};
    u32                             block_size{};
    std::vector<ResourceIndexEntry> resources;
    std::vector<FrameEntry>         frames;
};

// The payload codec, exposed because it is the part that can be proved against stock bytes: parse a
// real manifest's decompressed payload and re-emit it byte-identically.
std::vector<u8>  write_manifest_payload(const Manifest&);
Result<Manifest> read_manifest_payload(std::span<const u8>);

// The two payload layouts on disk. `Current` is the PC level manifest's, and the only one the
// functions above read or write. `Boot` is the layout of the PC boot manifest and of BOTH Quest
// manifests: each table descriptor carries 1<<32 at +24 and declares stride 32 for all three
// tables, the frame table's capacity may exceed its count, and every extended-info row carries 24
// bytes of extra data that are not zero.
enum class ManifestVariant : u8 { Current, Boot };

// A parsed payload plus what the Boot layout stores beyond `Manifest`, so it re-emits exactly.
struct ManifestPayload {
    ManifestVariant variant{ManifestVariant::Current};
    Manifest        manifest;
    u64             capacity[3]{};        // resource, extended-info and frame tables
    std::vector<u8> extinfo_extra;       // Boot: 24 bytes per resource row; Current: empty
};

// Win10 reads either layout, a Current one through the reader above. Android reads only Boot,
// the layout both Quest manifests use; a payload of the other layout is refused.
Result<ManifestPayload> read_manifest_payload(std::span<const u8>, platform::Platform);
std::vector<u8>         write_manifest_payload(const ManifestPayload&);

// A spec-conformant zstd frame carrying `content` in RAW (uncompressed) blocks.
//
// ★ WHY RAW BLOCKS. Emitting them needs no compressor, so this ships without vendoring libzstd --
//   `third_party/pins.tsv` is empty by policy and adding to it is not this packet's decision. A raw
//   block is a first-class zstd block type, so the frame is ordinary zstd and any conformant decoder
//   reads it; the cost is that the package file is larger than a compressed one would be. The frame
//   header MIRRORS the stock manifest's own bytes (descriptor 0x80, window descriptor 0x48 =
//   window_log 19) rather than inventing an equivalent encoding.
std::vector<u8> zstd_raw_frame(std::span<const u8> content);
// The size zstd_raw_frame gives content of this size.
std::size_t zstd_raw_frame_size(std::size_t content_size);

// One artifact to mount, addressed the way the engine addresses it.
//
// ★ THIS TAKES BYTES AND HASHES, NOT A `Package`, AND THE LAYER GRAPH IS WHY. `distribution` is
//   granted `foundation, assembler`, but `assembler`'s dependency on `document-model` is PRIVATE, so
//   including `echo/assembler/package.hpp` here does not compile — its own include of
//   `document-model/document.hpp` cannot be resolved. That is the graph working: a format writer has
//   no business reaching the document model. Taking the artifacts as a span keeps this module a pure
//   container writer, keeps it testable without an assembler, and leaves the one line that converts
//   a Package into these to the caller that legitimately sees both.
struct MountArtifact {
    u64                 type_hash{};
    u64                 resource_hash{};
    std::span<const u8> bytes;
};

// Writes the additive mount pair:
//   <stage_root>/<platform>/manifests/<016llx package_hash>
//   <stage_root>/<platform>/packages/<016llx package_hash>_0
// Additive by construction: one manifest and one package part, mounted on top of whatever the game
// already has. Nothing is repacked, and no stock file is read or written.
//
// `artifacts` are emitted in the order given, which becomes PACKING order -- the order stock uses,
// measured, and not the sorted-by-key order the corpus documentation claims. See engine_mount.cpp.
// Their (type_hash, resource_hash) keys must be unique and that IS checked: a duplicate is a resource
// that could never be addressed.
Status write_engine_mount(std::span<const MountArtifact> artifacts, u64 package_hash,
                          const std::filesystem::path& stage_root, std::string_view platform);
Status write_engine_mount(std::span<const MountArtifact> artifacts, u64 package_hash,
                          const std::filesystem::path& stage_root, platform::Platform);

}  // namespace echo::dist
