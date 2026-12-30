#include <echo/distribution/nevrres_writer.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>

#include <echo/distribution/nevrmap_format.hpp>

#include <zstd.h>

namespace echo::nevrmap {
namespace detail {
namespace {
std::atomic<WriterMutant> g_mutant{WriterMutant::None};
}
void         set_writer_mutant(WriterMutant m) noexcept { g_mutant.store(m); }
WriterMutant writer_mutant() noexcept { return g_mutant.load(); }
}  // namespace detail

namespace {

Diagnostic set_refusal(std::string_view reason, std::string message, std::string subject = {}) {
    return {Severity::Blocking, "NEVRRES." + std::string(reason), std::move(message), std::move(subject), {}};
}

std::string key_text(u64 type, u64 name) {
    char text[40];
    std::snprintf(text, sizeof text, "%016llx.%016llx", static_cast<unsigned long long>(type), static_cast<unsigned long long>(name));
    return text;
}

void put_u32(u8* at, u32 v) { std::memcpy(at, &v, 4); }
void put_u64(u8* at, u64 v) { std::memcpy(at, &v, 8); }
u32  get_u32(const u8* at) { u32 v; std::memcpy(&v, at, 4); return v; }
u64  get_u64(const u8* at) { u64 v; std::memcpy(&v, at, 8); return v; }

struct PlannedChunk {
    std::vector<u32> records;   // indices into the input, in table order
    u32              decompressed{};
};

struct Placement {
    u32 chunk{}, offset{};
};

// A chunk holding only zero-byte records still needs one decompressed byte: nevr refuses an empty chunk.
u32 chunk_bytes(u32 used) { return used == 0 ? 1 : used; }

std::vector<PlannedChunk> plan_chunks(std::span<const SetRecord> records, std::span<const u32> order, std::vector<Placement>& placed) {
    std::vector<PlannedChunk> chunks;
    PlannedChunk              open;
    const auto close = [&] {
        if (open.records.empty()) return;
        open.decompressed = chunk_bytes(open.decompressed);
        chunks.push_back(std::move(open));
        open = {};
    };
    for (const u32 i : order) {
        const SetRecord& r = records[i];
        const auto       n = static_cast<u32>(r.bytes.size());
        if (n > kBlockLimit) {
            close();
            placed[i] = {static_cast<u32>(chunks.size()), 0};
            chunks.push_back({{i}, n});
            continue;
        }
        if (!open.records.empty() && open.decompressed + n > kBlockLimit) close();
        placed[i] = {static_cast<u32>(chunks.size()), open.decompressed};
        open.records.push_back(i);
        open.decompressed += n;
        if (record_closes_chunk(r.type, r.name)) close();
    }
    close();
    return chunks;
}

struct CompressedFrame {
    std::vector<u8> bytes;
    bool            failed{};
};

CompressedFrame compress_chunk(ZSTD_CCtx* cctx, std::span<const SetRecord> records, const PlannedChunk& chunk, std::vector<u8>& gather) {
    std::span<const u8> source;
    if (chunk.records.size() == 1 && records[chunk.records[0]].bytes.size() > kBlockLimit) {
        source = records[chunk.records[0]].bytes;
    } else {
        gather.assign(chunk.decompressed, 0);
        std::size_t at = 0;
        for (const u32 i : chunk.records) {
            const std::span<const u8> b = records[i].bytes;
            if (!b.empty()) std::memcpy(gather.data() + at, b.data(), b.size());
            at += b.size();
        }
        source = gather;
    }
    CompressedFrame frame;
    frame.bytes.resize(ZSTD_compressBound(source.size()));
    const std::size_t n = ZSTD_compress2(cctx, frame.bytes.data(), frame.bytes.size(), source.data(), source.size());
    if (ZSTD_isError(n)) {
        frame.failed = true;
        frame.bytes.clear();
        return frame;
    }
    frame.bytes.resize(n);
    frame.bytes.shrink_to_fit();
    return frame;
}

// Frames are independent, and each is compressed by one single-threaded context, so the bytes do not depend on
// the thread count. Level 19 is the slow step of an export; a few workers keep it off the critical path.
std::vector<CompressedFrame> compress_chunks(std::span<const SetRecord> records, const std::vector<PlannedChunk>& chunks) {
    std::vector<CompressedFrame> frames(chunks.size());
    const unsigned           workers = std::clamp<unsigned>(std::thread::hardware_concurrency() / 2, 1u, 4u);
    std::atomic<std::size_t> next{0};
    const auto               work = [&] {
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        const bool ready = cctx != nullptr && !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, kZstdLevel)) &&
                           !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0)) &&
                           !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1));
        std::vector<u8> gather;
        for (std::size_t c = next++; c < chunks.size(); c = next++) {
            frames[c] = ready ? compress_chunk(cctx, records, chunks[c], gather) : CompressedFrame{{}, true};
        }
        ZSTD_freeCCtx(cctx);
    };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < std::min<std::size_t>(workers, chunks.size()); ++t) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    return frames;
}

}  // namespace

Result<std::vector<u8>> write_nevrres(std::span<const SetRecord> records) {
    if (records.empty()) return std::vector{set_refusal("NO_RECORDS", "A resource set holds at least one record.")};
    if (records.size() > 0x7FFFFFFFu) return std::vector{set_refusal("TOO_LARGE", "A resource set holds too many records.")};
    std::vector<Diagnostic> refusals;
    for (const SetRecord& r : records) {
        if (r.alignment == 0 || (r.alignment & (r.alignment - 1)) != 0 || r.alignment > kMaxAlignment) {
            refusals.push_back(set_refusal("RECORD_ALIGNMENT", "A record's alignment must be a power of two of at most 4096.", key_text(r.type, r.name)));
        }
        if (r.bytes.size() > kMaxRecordBytes) {
            refusals.push_back(set_refusal("SIZE_LIMIT", "A resource of more than 128 MiB cannot be served from the CDN.", key_text(r.type, r.name)));
        }
    }
    if (!refusals.empty()) return refusals;

    std::vector<u32> order(records.size());
    for (u32 i = 0; i < order.size(); ++i) order[i] = i;
    const auto key_less = [&](u32 a, u32 b) {
        return records[a].type != records[b].type ? records[a].type < records[b].type : records[a].name < records[b].name;
    };
    std::vector<u32> sorted = order;
    std::sort(sorted.begin(), sorted.end(), key_less);
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        const SetRecord& a = records[sorted[i - 1]];
        const SetRecord& b = records[sorted[i]];
        if (a.type == b.type && a.name == b.name) {
            return std::vector{set_refusal("DUPLICATE", "Two records share one (type, name) key.", key_text(a.type, a.name))};
        }
    }
    if (detail::writer_mutant() != detail::WriterMutant::InputOrder) order = std::move(sorted);

    std::vector<Placement>             placed(records.size());
    const std::vector<PlannedChunk>    chunks = plan_chunks(records, order, placed);
    std::vector<CompressedFrame>       frames = compress_chunks(records, chunks);
    if (std::any_of(frames.begin(), frames.end(), [](const CompressedFrame& f) { return f.failed; })) {
        return std::vector{set_refusal("COMPRESS", "zstd could not compress a frame of the resource set.")};
    }

    const u64 record_table = kSetHeaderBytes;
    const u64 chunk_table = record_table + u64{kSetRecordBytes} * records.size();
    const u64 override_table = chunk_table + u64{kSetChunkBytes} * chunks.size();
    u64       total = override_table;
    for (const CompressedFrame& f : frames) total += f.bytes.size();
    if (total > kMaxSetBytes) {
        return std::vector{set_refusal("TOO_LARGE", "The resource set would be " + std::to_string(total) + " bytes; it must stay under 4 GiB less 64 MiB.")};
    }

    std::vector<u8> out(static_cast<std::size_t>(total));
    u8* const       head = out.data();
    std::memcpy(head, "NEVRRES1", 8);
    put_u32(head + 0x08, kSetHeaderBytes);
    put_u32(head + 0x0c, static_cast<u32>(records.size()));
    put_u32(head + 0x10, static_cast<u32>(chunks.size()));
    put_u32(head + 0x14, 0);
    put_u64(head + 0x18, record_table);
    put_u64(head + 0x20, chunk_table);
    put_u64(head + 0x28, override_table);
    for (std::size_t row = 0; row < order.size(); ++row) {
        const SetRecord& r = records[order[row]];
        u8* const        p = head + record_table + row * kSetRecordBytes;
        put_u64(p, r.type);
        put_u64(p + 8, r.name);
        put_u32(p + 0x10, placed[order[row]].chunk);
        put_u32(p + 0x14, placed[order[row]].offset);
        put_u32(p + 0x18, static_cast<u32>(r.bytes.size()));
        put_u32(p + 0x1c, r.alignment);
    }
    u64 at = override_table;
    for (std::size_t c = 0; c < chunks.size(); ++c) {
        u8* const p = head + chunk_table + c * kSetChunkBytes;
        put_u32(p, 0);
        put_u32(p + 4, static_cast<u32>(at));
        put_u32(p + 8, static_cast<u32>(frames[c].bytes.size()));
        put_u32(p + 12, chunks[c].decompressed);
        std::memcpy(head + at, frames[c].bytes.data(), frames[c].bytes.size());
        at += frames[c].bytes.size();
        std::vector<u8>().swap(frames[c].bytes);
    }
    return out;
}

Status validate_nevrres(std::span<const u8> set) {
    const u64  size = set.size();
    const auto fail = [](std::string_view reason, std::string detail = {}) {
        return Status(std::vector{set_refusal(reason, "The resource set breaks nevr's rule " + std::string(reason) + detail + ".")});
    };
    const auto at_index = [](u64 i) { return " at index " + std::to_string(i); };
    if (size < kSetHeaderBytes) return fail("TOO_SMALL");
    const u8* const head = set.data();
    if (std::memcmp(head, "NEVRRES1", 8) != 0) return fail("MAGIC");
    if (get_u32(head + 8) != kSetHeaderBytes) return fail("HEADER");
    const u64 records = get_u32(head + 0x0c);
    const u64 chunks = get_u32(head + 0x10);
    const u64 overrides = get_u32(head + 0x14);
    const u64 record_table = get_u64(head + 0x18);
    const u64 chunk_table = get_u64(head + 0x20);
    const u64 override_table = get_u64(head + 0x28);
    if (records == 0) return fail("NO_RECORDS");
    const auto inside = [size](u64 off, u64 n) { return off <= size && n <= size - off; };
    if (!inside(record_table, records * kSetRecordBytes) || !inside(chunk_table, chunks * kSetChunkBytes) ||
        !inside(override_table, overrides * kSetOverrideBytes)) {
        return fail("TABLE_RANGE");
    }
    if (overrides != 0) return fail("OVERRIDES", ": a map's set only adds resources");

    std::vector<u32> decompressed(chunks);
    for (u64 i = 0; i < chunks; ++i) {
        const u8* const p = head + chunk_table + i * kSetChunkBytes;
        const u64       off = get_u32(p + 4);
        const u64       n = get_u32(p + 8);
        decompressed[i] = get_u32(p + 12);
        if (get_u32(p) != 0) return fail("CHUNK_RESERVED", at_index(i));
        if (n < 4 || !inside(off, n)) return fail("CHUNK_RANGE", at_index(i));
        if (get_u32(head + off) != kZstdMagic) return fail("CHUNK_NOT_ZSTD", at_index(i));
        if (decompressed[i] == 0) return fail("CHUNK_SIZE", at_index(i));
    }

    struct KeyHash {
        std::size_t operator()(const std::pair<u64, u64>& k) const noexcept { return static_cast<std::size_t>(k.first * 0x9E3779B97F4A7C15ULL ^ k.second); }
    };
    std::unordered_set<std::pair<u64, u64>, KeyHash> seen;
    seen.reserve(static_cast<std::size_t>(records));
    std::vector<u32>  in_chunk(chunks);
    std::vector<bool> holds_large(chunks);
    for (u64 i = 0; i < records; ++i) {
        const u8* const p = head + record_table + i * kSetRecordBytes;
        const u64       c = get_u32(p + 0x10);
        const u64       off = get_u32(p + 0x14);
        const u64       n = get_u32(p + 0x18);
        const u32       align = get_u32(p + 0x1c);
        if (c >= chunks) return fail("RECORD_CHUNK", at_index(i));
        const u64 d = decompressed[c];
        if (off > d || n > d - off) return fail("RECORD_RANGE", at_index(i));
        if (align == 0 || (align & (align - 1)) != 0 || align > kMaxAlignment) return fail("RECORD_ALIGNMENT", at_index(i));
        if (n <= kBlockLimit) {
            if (d > kBlockLimit) return fail("RECORD_IN_LARGE_CHUNK", at_index(i));
        } else if (off != 0 || n != d) {
            return fail("RECORD_NOT_ALONE", at_index(i));
        } else {
            holds_large[c] = true;
        }
        ++in_chunk[c];
        if (!seen.emplace(get_u64(p), get_u64(p + 8)).second) return fail("DUPLICATE", at_index(i));
    }
    for (u64 i = 0; i < records; ++i) {
        const u32 c = get_u32(head + record_table + i * kSetRecordBytes + 0x10);
        if (holds_large[c] && in_chunk[c] > 1) return fail("RECORD_NOT_ALONE", at_index(i));
    }
    return {};
}

std::vector<SetFrame> nevrres_frames(std::span<const u8> set) {
    std::vector<SetFrame> frames;
    if (!validate_nevrres(set).ok()) return frames;
    const u64 chunks = get_u32(set.data() + 0x10);
    const u64 chunk_table = get_u64(set.data() + 0x20);
    for (u64 i = 0; i < chunks; ++i) {
        const u8* const p = set.data() + chunk_table + i * kSetChunkBytes;
        frames.push_back({get_u32(p + 4), get_u32(p + 8)});
    }
    std::sort(frames.begin(), frames.end(), [](const SetFrame& a, const SetFrame& b) { return a.offset < b.offset; });
    return frames;
}

}  // namespace echo::nevrmap
