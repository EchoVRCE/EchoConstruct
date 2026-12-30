#include <echo/distribution/engine_mount.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace echo::dist {
namespace {

// ── What the stock bytes say, where the corpus's own documentation says otherwise ───────────────
//
// The format below was read out of `_data/5932408047/rad15/win10/manifests/48037dc70b0ecab2`
// (69,712 resources, 10,326 frames, 3 package parts, regenerated 2024-12). Three documented claims
// did not survive contact with it, and the bytes were followed:
//
// ★ 1. THE `header_size` FIELD IS NOT A SIZE OR AN OFFSET — IT IS AN ALLOCATOR ARGUMENT.
//      `ENGINE_PRIMER` §2.3 and echomod's `manifest.py` both take it as the offset of the stream and
//      slice `data[header_size:]`. The two stock manifests carry 24 and 16 there and BOTH have their
//      zstd frame magic at offset 24, so echomod cannot open the 16 one at all — it hands 8 junk
//      bytes to the decompressor and raises. The wrapper decoder (`csyscompression.cpp`) reads the
//      payload from a hardcoded +24 for all three magics it knows (`NONE`, `ZSTD`, `" LZ4"`), and
//      uses the +4 field only to choose between the aligned and the plain allocator. So the header
//      is FIXED at 24 bytes: {u32 magic, u32 alloc_align, u64 decompressed, u64 compressed}.
//
// ★ 2. THE 512 KiB CEILING IS ON A DECLARED HEADER FIELD, NOT ON FRAMES. The engine's "Loading
//      package data %s using larger block size (%u) than what we were initialized with %u" compares
//      the u32 at PAYLOAD+4 against a hardcoded 0x80000, once, at mount. It never looks at a frame.
//      3,741 of the 10,326 stock frames decompress to more than 524,288 bytes and the largest is
//      120,763,408, so the documented reading — that frames must be under 512 KiB — is refuted by
//      the game's own data. 524,288 is used below only because it is what the stock packer targets,
//      and an artifact larger than that gets a frame to itself, which is what stock does. This
//      writer emits block_size = 0, as the current-format stock manifest does, which passes.
//
// ★ 3. THERE ARE NO TRAILING BYTES. `ENGINE_PRIMER` §2.3 records "~16 trailing bytes, purpose
//      unresolved". The payload is 5,184,672 bytes and 192 + 69712*32 + 69712*40 + 10326*16 is
//      5,184,672 exactly, so the trailing region is empty in the current format.
//
// Two properties are DERIVED rather than stored, and `read_manifest_payload` REFUSES a file that
// breaks either, so "we re-emit stock byte-for-byte" stays a claim about the whole file:
//   - the extended-info table is 1:1 with the resource table on (type_hash, resource_hash), in the
//     same order — true for all 69,712 stock rows;
//   - its 24 trailing bytes are zero — true for all 69,712 stock rows.

constexpr std::size_t kPayloadHeader = 192;   // u64 count + 3 x 56-byte descriptor + 2 x 8-byte gap
constexpr std::size_t kResourceStride = 32;
constexpr std::size_t kExtInfoStride = 40;
constexpr std::size_t kFrameStride = 16;

// The stock packer's target frame size. Not a ceiling — see note 2.
constexpr std::size_t kFrameTarget = 524288;

// zstd: Block_Maximum_Size is min(Window_Size, 128 KiB), and the window declared below is 512 KiB.
constexpr std::size_t kZstdMaxBlock = 131072;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

void put(std::vector<u8>& out, const void* src, std::size_t n) {
    const auto* p = static_cast<const u8*>(src);
    out.insert(out.end(), p, p + n);
}

void put_u32(std::vector<u8>& out, u32 v) { put(out, &v, 4); }
void put_u64(std::vector<u8>& out, u64 v) { put(out, &v, 8); }

u32 get_u32(std::span<const u8> b, std::size_t at) {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

u64 get_u64(std::span<const u8> b, std::size_t at) {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

// {0, total_byte_size, 0, 0, stride, capacity, element_count}. The three zero words are zero in
// every current-format stock descriptor; live they are a data pointer, an allocator pointer and a
// flags pair, none of which mean anything on disk.
//
// ★ THE ELEMENT COUNT THE ENGINE ITERATES IS THE LAST WORD (+48), NOT +40. Proved by the boot
//   manifest, whose frame descriptor carries 32 at +40 and 21 at +48: 21 is the number of frames
//   actually on disk, and taking +40 overruns the payload by 176 bytes. This writer emits the two
//   equal, so the bytes are the same either way — but a reader that has them swapped misreads real
//   files. ★ AND THE STRIDE WORD IS IGNORED BY THE ENGINE: 32/40/16 are hardcoded in its table
//   reader, which is how the boot manifest gets away with declaring 32 for all three.
void put_descriptor(std::vector<u8>& out, u64 stride, u64 count) {
    put_u64(out, 0);
    put_u64(out, stride * count);
    put_u64(out, 0);
    put_u64(out, 0);
    put_u64(out, stride);
    put_u64(out, count);
    put_u64(out, count);
}

std::string hex64(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

}  // namespace

// ── The zstd frame ──────────────────────────────────────────────────────────────────────────────
std::size_t zstd_raw_frame_size(std::size_t content_size) {
    const std::size_t blocks = std::max<std::size_t>(1, (content_size + kZstdMaxBlock - 1) / kZstdMaxBlock);
    return 4 + 2 + (content_size > 0xFFFFFFFFull ? 8 : 4) + 3 * blocks + content_size;
}

std::vector<u8> zstd_raw_frame(std::span<const u8> content) {
    std::vector<u8> out;
    out.reserve(zstd_raw_frame_size(content.size()));
    const u8        magic[4] = {0x28, 0xB5, 0x2F, 0xFD};
    put(out, magic, 4);
    // Frame_Header_Descriptor and Window_Descriptor, MIRRORED from the stock manifest's own frame
    // rather than derived: 0x80 is Frame_Content_Size_flag 2 (a 4-byte content size follows), no
    // single-segment, no checksum, no dictionary; 0x48 is window exponent 9, i.e. window_log 19,
    // the value the packer is documented to use. Content above 4 GiB needs the 8-byte size form.
    const bool wide = content.size() > 0xFFFFFFFFull;
    out.push_back(wide ? static_cast<u8>(0xC0) : static_cast<u8>(0x80));
    out.push_back(static_cast<u8>(0x48));
    if (wide) {
        put_u64(out, content.size());
    } else {
        put_u32(out, static_cast<u32>(content.size()));
    }

    std::size_t at = 0;
    do {
        const std::size_t n = std::min(kZstdMaxBlock, content.size() - at);
        const bool        last = at + n == content.size();
        // Block_Header is 24 bits little-endian: (Block_Size << 3) | (Block_Type << 1) | Last_Block.
        // Block_Type 0 is Raw_Block — the payload is copied out verbatim.
        const u32 header = (static_cast<u32>(n) << 3) | (last ? 1u : 0u);
        out.push_back(static_cast<u8>(header & 0xFFu));
        out.push_back(static_cast<u8>((header >> 8) & 0xFFu));
        out.push_back(static_cast<u8>((header >> 16) & 0xFFu));
        if (n != 0) put(out, content.data() + at, n);
        at += n;
    } while (at < content.size());
    return out;
}

// ── The manifest payload ────────────────────────────────────────────────────────────────────────
std::vector<u8> write_manifest_payload(const Manifest& manifest) {
    std::vector<u8> out;
    const auto      n_res = static_cast<u64>(manifest.resources.size());
    const auto      n_frames = static_cast<u64>(manifest.frames.size());
    out.reserve(kPayloadHeader + manifest.resources.size() * (kResourceStride + kExtInfoStride)
                + manifest.frames.size() * kFrameStride);

    put_u32(out, manifest.package_count);
    put_u32(out, manifest.block_size);
    put_descriptor(out, kResourceStride, n_res);
    put_u64(out, 0);   // the gap between descriptor 0 and 1
    put_descriptor(out, kExtInfoStride, n_res);
    put_u64(out, 0);   // and between 1 and 2
    put_descriptor(out, kFrameStride, n_frames);

    for (const ResourceIndexEntry& e : manifest.resources) {
        put_u64(out, e.type_hash);
        put_u64(out, e.resource_hash);
        put_u32(out, e.frame_index);
        put_u32(out, e.offset);
        put_u32(out, e.size);
        put_u32(out, e.package_index);
    }
    const u8 zeros[24] = {};
    for (const ResourceIndexEntry& e : manifest.resources) {
        put_u64(out, e.type_hash);
        put_u64(out, e.resource_hash);
        put(out, zeros, sizeof zeros);
    }
    for (const FrameEntry& f : manifest.frames) {
        put_u32(out, f.package_path_index);
        put_u32(out, f.cumulative_offset);
        put_u32(out, f.compressed_size);
        put_u32(out, f.decompressed_size);
    }
    return out;
}

Result<Manifest> read_manifest_payload(std::span<const u8> payload) {
    const auto fail = [](std::string code, std::string message) {
        return Result<Manifest>(
            std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
    };
    if (payload.size() < kPayloadHeader) {
        return fail("DIST.MANIFEST.SHORT", "the payload is shorter than the 192-byte table header");
    }

    Manifest manifest;
    manifest.package_count = get_u32(payload, 0);
    manifest.block_size = get_u32(payload, 4);

    struct Desc {
        u64 total{}, stride{}, count{}, capacity{};
    };
    Desc              desc[3];
    const std::size_t at[3] = {8, 72, 136};
    for (int i = 0; i < 3; ++i) {
        const std::size_t d = at[static_cast<std::size_t>(i)];
        // The three words this writer emits as zero must BE zero, or re-emitting would drop them.
        if (get_u64(payload, d) != 0 || get_u64(payload, d + 16) != 0
            || get_u64(payload, d + 24) != 0) {
            return fail("DIST.MANIFEST.DESC_RESERVED",
                        "table descriptor " + std::to_string(i)
                            + " carries a non-zero reserved word, which this writer would not "
                              "reproduce. Refusing rather than re-emitting it wrong.");
        }
        // count is the LAST word (+48) and capacity the one before it (+40) -- see put_descriptor.
        desc[static_cast<std::size_t>(i)] = {get_u64(payload, d + 8), get_u64(payload, d + 32),
                                             get_u64(payload, d + 48), get_u64(payload, d + 40)};
        const Desc& x = desc[static_cast<std::size_t>(i)];
        if (x.total != x.stride * x.count || x.capacity != x.count) {
            return fail("DIST.MANIFEST.DESC_DERIVED",
                        "table descriptor " + std::to_string(i)
                            + " has a total_byte_size or capacity this writer derives differently");
        }
    }
    if (get_u64(payload, 64) != 0 || get_u64(payload, 128) != 0) {
        return fail("DIST.MANIFEST.GAP", "the 8-byte gap between table descriptors is not zero");
    }
    // ★ A REPRODUCIBILITY GATE, NOT A VERDICT ON THE FILE. The engine IGNORES these stride words --
    //   32/40/16 are hardcoded in its table reader -- and the boot manifest declares 32 for all
    //   three and loads fine. This reader refuses such a file because THIS WRITER would re-emit
    //   32/40/16 and the bytes would differ, not because the file is malformed.
    if (desc[0].stride != kResourceStride || desc[1].stride != kExtInfoStride
        || desc[2].stride != kFrameStride) {
        return fail("DIST.MANIFEST.STRIDE",
                    "a table descriptor declares a stride this writer does not emit; the engine "
                    "ignores the field, but re-emitting the file would not reproduce it");
    }
    if (desc[0].count != desc[1].count) {
        return fail("DIST.MANIFEST.EXTINFO_COUNT",
                    "the extended-info table is not 1:1 with the resource table");
    }

    const std::size_t t0 = kPayloadHeader;
    const std::size_t t1 = t0 + static_cast<std::size_t>(desc[0].count) * kResourceStride;
    const std::size_t t2 = t1 + static_cast<std::size_t>(desc[1].count) * kExtInfoStride;
    const std::size_t end = t2 + static_cast<std::size_t>(desc[2].count) * kFrameStride;
    if (end > payload.size()) {
        return fail("DIST.MANIFEST.TRUNCATED", "the declared tables run past the end of the payload");
    }
    if (end != payload.size()) {
        return fail("DIST.MANIFEST.TRAILING",
                    "the payload carries " + std::to_string(payload.size() - end)
                        + " bytes after the frame table, which this writer does not emit");
    }

    manifest.resources.reserve(static_cast<std::size_t>(desc[0].count));
    for (u64 i = 0; i < desc[0].count; ++i) {
        const std::size_t e = t0 + static_cast<std::size_t>(i) * kResourceStride;
        manifest.resources.push_back({get_u64(payload, e), get_u64(payload, e + 8),
                                      get_u32(payload, e + 16), get_u32(payload, e + 20),
                                      get_u32(payload, e + 24), get_u32(payload, e + 28)});
    }
    for (u64 i = 0; i < desc[1].count; ++i) {
        const std::size_t         e = t1 + static_cast<std::size_t>(i) * kExtInfoStride;
        const ResourceIndexEntry& r = manifest.resources[static_cast<std::size_t>(i)];
        if (get_u64(payload, e) != r.type_hash || get_u64(payload, e + 8) != r.resource_hash) {
            return fail("DIST.MANIFEST.EXTINFO_KEY",
                        "extended-info row " + std::to_string(i)
                            + " does not carry the same key as the resource row at that index");
        }
        for (std::size_t k = 16; k < kExtInfoStride; ++k) {
            if (payload[e + k] != 0) {
                return fail("DIST.MANIFEST.EXTINFO_EXTRA",
                            "extended-info row " + std::to_string(i)
                                + " carries non-zero extra data, which this writer derives as zero");
            }
        }
    }
    manifest.frames.reserve(static_cast<std::size_t>(desc[2].count));
    for (u64 i = 0; i < desc[2].count; ++i) {
        const std::size_t e = t2 + static_cast<std::size_t>(i) * kFrameStride;
        manifest.frames.push_back({get_u32(payload, e), get_u32(payload, e + 4),
                                   get_u32(payload, e + 8), get_u32(payload, e + 12)});
    }
    return Result<Manifest>(std::move(manifest));
}

// ── The Boot layout ─────────────────────────────────────────────────────────────────────────────
// Measured on the PC boot manifest and both Quest manifests: every descriptor is
// {0, real_stride * capacity, 0, 1<<32, 32, capacity, count}, the tables are packed by count, and
// the frame table's capacity can exceed its count (32 and 20 in the Quest boot manifest).
namespace {

constexpr u64         kBootDescriptorWord3 = u64{1} << 32;
constexpr u64         kBootDeclaredStride = 32;
constexpr std::size_t kExtInfoExtra = kExtInfoStride - 16;

bool is_boot_layout(std::span<const u8> payload) {
    return payload.size() >= kPayloadHeader && get_u64(payload, 8 + 24) == kBootDescriptorWord3;
}

Result<ManifestPayload> read_boot_payload(std::span<const u8> payload) {
    const auto fail = [](std::string code, std::string message) {
        return Result<ManifestPayload>(
            std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
    };
    ManifestPayload out;
    out.variant = ManifestVariant::Boot;
    out.manifest.package_count = get_u32(payload, 0);
    out.manifest.block_size = get_u32(payload, 4);

    const std::size_t at[3] = {8, 72, 136};
    const std::size_t stride[3] = {kResourceStride, kExtInfoStride, kFrameStride};
    u64               count[3] = {};
    for (std::size_t i = 0; i < 3; ++i) {
        const std::size_t d = at[i];
        const std::string table = "table descriptor " + std::to_string(i);
        if (get_u64(payload, d) != 0 || get_u64(payload, d + 16) != 0
            || get_u64(payload, d + 24) != kBootDescriptorWord3) {
            return fail("DIST.MANIFEST.BOOT_DESC_RESERVED",
                        table + " does not carry the Boot layout's reserved words {0, 0, 1<<32}");
        }
        if (get_u64(payload, d + 32) != kBootDeclaredStride) {
            return fail("DIST.MANIFEST.BOOT_STRIDE",
                        table + " declares a stride other than the Boot layout's 32");
        }
        const u64 capacity = get_u64(payload, d + 40);
        count[i] = get_u64(payload, d + 48);
        if (capacity > payload.size() || count[i] > capacity
            || get_u64(payload, d + 8) != stride[i] * capacity) {
            return fail("DIST.MANIFEST.BOOT_DESC_DERIVED",
                        table + " has a count above its capacity, or a total_byte_size other than "
                                "stride x capacity");
        }
        out.capacity[i] = capacity;
    }
    if (get_u64(payload, 64) != 0 || get_u64(payload, 128) != 0) {
        return fail("DIST.MANIFEST.GAP", "the 8-byte gap between table descriptors is not zero");
    }
    if (count[0] != count[1] || out.capacity[0] != out.capacity[1]) {
        return fail("DIST.MANIFEST.EXTINFO_COUNT",
                    "the extended-info table is not 1:1 with the resource table");
    }

    const std::size_t rows = static_cast<std::size_t>(count[0]);
    const std::size_t frames = static_cast<std::size_t>(count[2]);
    const std::size_t t0 = kPayloadHeader;
    const std::size_t t1 = t0 + rows * kResourceStride;
    const std::size_t t2 = t1 + rows * kExtInfoStride;
    const std::size_t end = t2 + frames * kFrameStride;
    if (end > payload.size()) {
        return fail("DIST.MANIFEST.TRUNCATED", "the declared tables run past the end of the payload");
    }
    if (end != payload.size()) {
        return fail("DIST.MANIFEST.TRAILING",
                    "the payload carries " + std::to_string(payload.size() - end)
                        + " bytes after the frame table, which the Boot layout does not hold");
    }

    out.manifest.resources.reserve(rows);
    for (std::size_t i = 0; i < rows; ++i) {
        const std::size_t e = t0 + i * kResourceStride;
        out.manifest.resources.push_back({get_u64(payload, e), get_u64(payload, e + 8),
                                          get_u32(payload, e + 16), get_u32(payload, e + 20),
                                          get_u32(payload, e + 24), get_u32(payload, e + 28)});
    }
    out.extinfo_extra.reserve(rows * kExtInfoExtra);
    for (std::size_t i = 0; i < rows; ++i) {
        const std::size_t         e = t1 + i * kExtInfoStride;
        const ResourceIndexEntry& r = out.manifest.resources[i];
        if (get_u64(payload, e) != r.type_hash || get_u64(payload, e + 8) != r.resource_hash) {
            return fail("DIST.MANIFEST.EXTINFO_KEY",
                        "extended-info row " + std::to_string(i)
                            + " does not carry the same key as the resource row at that index");
        }
        out.extinfo_extra.insert(out.extinfo_extra.end(), payload.begin() + static_cast<std::ptrdiff_t>(e + 16),
                                 payload.begin() + static_cast<std::ptrdiff_t>(e + kExtInfoStride));
    }
    out.manifest.frames.reserve(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        const std::size_t e = t2 + i * kFrameStride;
        out.manifest.frames.push_back({get_u32(payload, e), get_u32(payload, e + 4),
                                       get_u32(payload, e + 8), get_u32(payload, e + 12)});
    }
    return Result<ManifestPayload>(std::move(out));
}

void put_boot_descriptor(std::vector<u8>& out, u64 stride, u64 capacity, u64 count) {
    put_u64(out, 0);
    put_u64(out, stride * capacity);
    put_u64(out, 0);
    put_u64(out, kBootDescriptorWord3);
    put_u64(out, kBootDeclaredStride);
    put_u64(out, capacity);
    put_u64(out, count);
}

}  // namespace

Result<ManifestPayload> read_manifest_payload(std::span<const u8> payload, platform::Platform target) {
    if (is_boot_layout(payload)) return read_boot_payload(payload);
    if (target == platform::Platform::Android) {
        return Result<ManifestPayload>(std::vector<Diagnostic>{blocking(
            "DIST.MANIFEST.NOT_BOOT",
            "an Android manifest payload must use the Boot layout (1<<32 at +24 of table descriptor "
            "0); this one does not, so it is not a Quest manifest or its header is damaged")});
    }
    Result<Manifest> current = read_manifest_payload(payload);
    if (!current.has_value()) {
        return Result<ManifestPayload>(
            std::vector<Diagnostic>(current.diagnostics().begin(), current.diagnostics().end()));
    }
    ManifestPayload out;
    out.manifest = std::move(current.value());
    out.capacity[0] = out.capacity[1] = out.manifest.resources.size();
    out.capacity[2] = out.manifest.frames.size();
    return Result<ManifestPayload>(std::move(out));
}

// A Boot row past the end of `extinfo_extra` gets zero extra bytes, and a capacity below its count
// is raised to the count.
std::vector<u8> write_manifest_payload(const ManifestPayload& payload) {
    if (payload.variant == ManifestVariant::Current) return write_manifest_payload(payload.manifest);

    const Manifest& manifest = payload.manifest;
    const u64       n_res = manifest.resources.size();
    const u64       n_frames = manifest.frames.size();
    std::vector<u8> out;
    out.reserve(kPayloadHeader + manifest.resources.size() * (kResourceStride + kExtInfoStride)
                + manifest.frames.size() * kFrameStride);
    put_u32(out, manifest.package_count);
    put_u32(out, manifest.block_size);
    put_boot_descriptor(out, kResourceStride, std::max(payload.capacity[0], n_res), n_res);
    put_u64(out, 0);
    put_boot_descriptor(out, kExtInfoStride, std::max(payload.capacity[1], n_res), n_res);
    put_u64(out, 0);
    put_boot_descriptor(out, kFrameStride, std::max(payload.capacity[2], n_frames), n_frames);

    for (const ResourceIndexEntry& e : manifest.resources) {
        put_u64(out, e.type_hash);
        put_u64(out, e.resource_hash);
        put_u32(out, e.frame_index);
        put_u32(out, e.offset);
        put_u32(out, e.size);
        put_u32(out, e.package_index);
    }
    const u8 zeros[kExtInfoExtra] = {};
    for (std::size_t i = 0; i < manifest.resources.size(); ++i) {
        put_u64(out, manifest.resources[i].type_hash);
        put_u64(out, manifest.resources[i].resource_hash);
        const std::size_t at = i * kExtInfoExtra;
        put(out, at + kExtInfoExtra <= payload.extinfo_extra.size() ? payload.extinfo_extra.data() + at : zeros,
            kExtInfoExtra);
    }
    for (const FrameEntry& f : manifest.frames) {
        put_u32(out, f.package_path_index);
        put_u32(out, f.cumulative_offset);
        put_u32(out, f.compressed_size);
        put_u32(out, f.decompressed_size);
    }
    return out;
}

// ── The mount pair ──────────────────────────────────────────────────────────────────────────────
Status write_engine_mount(std::span<const MountArtifact> artifacts, u64 package_hash,
                          const std::filesystem::path& stage_root, std::string_view platform) {
    if (artifacts.empty()) {
        return Status({blocking("DIST.MOUNT.EMPTY",
                                "a mount with no artifacts is not a level and would load nothing")});
    }

    // ★★ THE RESOURCE TABLE IS NOT A SORTED SEARCH TABLE, AND THIS GUARD USED TO SAY IT WAS.
    //
    //    `ENGINE_PRIMER` §2.3 records it as "sorted signed ascending by (type_hash, resource_hash)
    //    for binary search", `07` §4 carries that forward as a format constraint, and echomod's
    //    `Manifest.find_resource` binary-searches on it. MEASURED over the stock manifest's 69,712
    //    rows, all three are wrong: the table is neither signed- nor unsigned-ascending on that key,
    //    on either column, in either direction, and by byte comparison either way — every one of
    //    those gives roughly 31,000-38,000 inversions in 69,711 adjacent pairs, which is what
    //    unsorted looks like. echomod's own binary search finds 20 of our 40 resources for exactly
    //    this reason, and would miss stock rows too.
    //
    // ★ WHAT IT IS ORDERED BY IS PACKING ORDER — (package_index, frame_index, offset), 0 inversions
    //   in 69,711 pairs. The binary search `ENGINE_PRIMER` describes is over the engine's LIVE
    //   `CResourceManager` table, which it builds and sorts itself; the manifest's table is walked.
    //   This writer emits packing order by construction, because it assigns frames and offsets as it
    //   walks the artifacts, so it matches stock without needing to sort anything.
    //
    // ★ SO THE BLOCKING CHECK IS THE PROPERTY THAT IS ACTUALLY TRUE OF STOCK: the key is UNIQUE
    //   (69,712 distinct keys in 69,712 rows, 0 duplicates). A duplicate is unambiguously broken —
    //   one of the two could never be addressed — whereas refusing an "unsorted" table would reject
    //   every manifest the game itself ships.
    // ★ ALL PAIRS, NOT ADJACENT ONES. This compared neighbours, which is only sound on a table
    //   sorted by key -- and the table is deliberately in PACKING order, so two rows with the same
    //   key can sit anywhere. The check was quietly weaker than it read. A duplicate is unambiguously
    //   broken: only one of the two could ever be addressed.
    {
        std::vector<std::pair<u64, u64>> keys;
        keys.reserve(artifacts.size());
        for (const MountArtifact& a : artifacts) keys.emplace_back(a.type_hash, a.resource_hash);
        std::sort(keys.begin(), keys.end());
        const auto clash = std::adjacent_find(keys.begin(), keys.end());
        if (clash != keys.end()) {
            return Status({blocking("DIST.MOUNT.DUPLICATE",
                                    "two artifacts carry the same (type_hash, resource_hash); only "
                                    "one of them could ever be addressed")});
        }
    }

    // ★ EVERY FIELD BELOW COMES FROM THE ARTIFACT IN HAND. A size carried over from a stock manifest
    //   would point the engine at a span that is not there — our re-baked CBVH is 10,655,536 B where
    //   stock's is 11,931,472 B — so nothing here is copied from anywhere.
    Manifest manifest;
    manifest.package_count = 1;
    // 0, as the current-format stock manifest carries. The engine's mount guard is
    // `block_size > 0x80000` on this field alone, so 0 passes; the boot manifest sits on the
    // boundary at exactly 0x80000.
    manifest.block_size = 0;
    manifest.resources.reserve(artifacts.size());

    std::vector<u8> part;    // the package part file: frames, concatenated
    std::vector<u8> frame;   // the frame being filled

    // ★ THE WRITER CHECKS ITS OWN ARITHMETIC BEFORE THE FRAME LEAVES ITS HANDS. Every artifact
    //   assigned to this frame must be readable back out of it at the (offset, size) the index
    //   records. That is what makes "the container carries what it was handed" a property of the
    //   writer rather than an opinion of a harness downstream.
    //   ★ WHAT IT CANNOT CHECK, said plainly: whether the caller handed over everything it MEANT to.
    //   A pair built from an artifact list that silently omits a resource is well-formed and
    //   self-consistent; only a comparison against an expectation catches that, and that check lives
    //   at the staging boundary, not here.
    bool       retrievable = true;
    std::vector<std::size_t> in_frame;
    const auto flush_frame = [&]() {
        if (frame.empty()) return;
        for (std::size_t k : in_frame) {
            const ResourceIndexEntry& row = manifest.resources[k];
            const MountArtifact&      src = artifacts[k];
            if (static_cast<std::size_t>(row.offset) + row.size > frame.size()
                || std::memcmp(frame.data() + row.offset, src.bytes.data(), row.size) != 0) {
                retrievable = false;
            }
        }
        in_frame.clear();
        const std::vector<u8> encoded = zstd_raw_frame(frame);
        manifest.frames.push_back({0, static_cast<u32>(part.size()),
                                   static_cast<u32>(encoded.size()),
                                   static_cast<u32>(frame.size())});
        part.insert(part.end(), encoded.begin(), encoded.end());
        frame.clear();
    };

    for (const MountArtifact& artifact : artifacts) {
        if (artifact.bytes.size() > 0xFFFFFFFFull) {
            return Status({blocking("DIST.MOUNT.ARTIFACT_TOO_LARGE",
                                    "an artifact is larger than the u32 size field can describe")});
        }
        // An artifact bigger than the target gets a frame to itself rather than being split: a
        // resource is addressed as (frame_index, offset, size) and cannot straddle two frames.
        if (!frame.empty() && frame.size() + artifact.bytes.size() > kFrameTarget) flush_frame();

        manifest.resources.push_back({artifact.type_hash, artifact.resource_hash,
                                      static_cast<u32>(manifest.frames.size()),
                                      static_cast<u32>(frame.size()),
                                      static_cast<u32>(artifact.bytes.size()),
                                      // ★ NOT A PACKAGE INDEX — IT IS THE ALLOCATION ALIGNMENT for
                                      // the decompressed frame buffer. The resolver forwards this
                                      // word into the IO request, which carries it to the block
                                      // reader's ALIGNED-allocate call. Package selection is
                                      // FrameEntry::package_path_index and nothing else.
                                      // Corroborated on disk: it is uniform per file and differs
                                      // BETWEEN files — 1 in all 69,712 rows of the 3-part manifest,
                                      // 16 in all 43 rows of the 1-part one, which is meaningless as
                                      // a package index and sane as an alignment. 0 would be unsafe:
                                      // that allocate path has no zero guard.
                                      1});
        in_frame.push_back(manifest.resources.size() - 1);
        frame.insert(frame.end(), artifact.bytes.begin(), artifact.bytes.end());
    }
    flush_frame();

    if (!retrievable) {
        return Status({blocking("DIST.MOUNT.NOT_RETRIEVABLE",
                                "an artifact cannot be read back out of the frame at the offset and "
                                "length the index records for it, so the package would describe "
                                "bytes it does not carry")});
    }
    // ★ THE ARITHMETIC FLOOR: a package part cannot be smaller than the payload it claims to hold.
    //   Stated honestly, this cannot fail once the retrievability check above has passed -- raw
    //   blocks only add framing -- so it is a cheap tripwire on the accounting, not the guard that
    //   catches a MISSING artifact. What it does catch, loudly and offline, is any future change
    //   that starts compressing or eliding payload while the index keeps claiming the old sizes.
    std::size_t claimed = 0;
    for (const MountArtifact& artifact : artifacts) claimed += artifact.bytes.size();
    if (part.size() < claimed) {
        return Status({blocking("DIST.MOUNT.PART_TOO_SMALL",
                                "the package part is " + std::to_string(part.size())
                                    + " bytes but its resources claim " + std::to_string(claimed)
                                    + "; a container cannot be smaller than what it carries")});
    }

    // ★ THE PACKAGE END MARKERS, which stock has and this writer did not. After the data frames the
    //   stock frame table carries one row per package part holding {part_index, part_byte_size, 0,
    //   0}, then a single all-zero terminator: the 3-part manifest's last four rows are
    //   (0, 2147000082, 0, 0) (1, 2142591528, 0, 0) (2, 814089674, 0, 0) (0, 0, 0, 0), and those
    //   three offsets are the exact byte sizes of `_0`, `_1` and `_2`. So its 10,326 frames are
    //   10,322 data frames plus 3 markers plus 1 terminator. No engine code has been found that
    //   READS them, but the game ships them, which is the evidence that it tolerates them — and
    //   matching the shape of the artifact we are imitating costs 32 bytes.
    manifest.frames.push_back({0, static_cast<u32>(part.size()), 0, 0});
    manifest.frames.push_back({0, 0, 0, 0});

    if (part.size() > 0xFFFFFFFFull) {
        return Status({blocking("DIST.MOUNT.PART_TOO_LARGE",
                                "the package part exceeds the u32 offsets the frame table can "
                                "address; a second part would be needed")});
    }

    const std::vector<u8> manifest_payload = write_manifest_payload(manifest);
    const std::vector<u8> manifest_frame = zstd_raw_frame(manifest_payload);

    std::vector<u8> manifest_file;
    const char      magic[4] = {'Z', 'S', 'T', 'D'};
    put(manifest_file, magic, 4);
    put_u32(manifest_file, 24);
    put_u64(manifest_file, manifest_payload.size());
    put_u64(manifest_file, manifest_frame.size());
    manifest_file.insert(manifest_file.end(), manifest_frame.begin(), manifest_frame.end());

    const std::string           name = hex64(package_hash);
    const std::filesystem::path root = stage_root / std::filesystem::path(std::string(platform));
    std::error_code             ec;
    std::filesystem::create_directories(root / "manifests", ec);
    std::filesystem::create_directories(root / "packages", ec);

    Status wrote = fs_bytes::write_all_bytes(root / "manifests" / name, manifest_file);
    const Status part_wrote = fs_bytes::write_all_bytes(root / "packages" / (name + "_0"), part);
    for (const Diagnostic& d : part_wrote.diagnostics()) wrote.add(d);
    return wrote;
}

Status write_engine_mount(std::span<const MountArtifact> artifacts, u64 package_hash,
                          const std::filesystem::path& stage_root, platform::Platform target) {
    return write_engine_mount(artifacts, package_hash, stage_root, platform::platform_dir(target));
}

}  // namespace echo::dist
