#pragma once

// FMT-Laws — the shared cross-codec descriptor rules (04 §4.2.0, `10` Wave 1).
//
// Every one of these was a RETRACTION: the weaker form passed on a corpus that could not falsify it
// and was written down as if measured. A codec that re-derives any of them fails review.

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

namespace echo::codec_bytes {

// NRadEngine::CTable<T> / CTableXT<T> — CMemBlock + 24. 56 bytes, little-endian, no padding.
struct RadTableDesc {
    std::uint64_t p_data{};        // 0 on disk
    std::uint64_t size{};          // LAW D1: entry_size * CAPACITY, never * count
    std::uint64_t p_allocator{};   // 0 on disk
    std::uint32_t alignment{};     // extra alignment request; 0 = none
    std::uint32_t flags{};         // 1 on disk
    std::uint64_t grow_chunk{};    // Grow() floor: cap += max(grow_chunk, cap)
    std::uint64_t capacity{};      // >= count. INDEPENDENT MODEL STATE — never recomputed from count
    std::uint64_t count{};         // rows actually streamed
};
static_assert(sizeof(RadTableDesc) == 56, "the on-disk descriptor is 56 bytes");

inline RadTableDesc read_desc(ByteReader& r) {
    RadTableDesc d;
    d.p_data = r.u64();
    d.size = r.u64();
    d.p_allocator = r.u64();
    d.alignment = r.u32();
    d.flags = r.u32();
    d.grow_chunk = r.u64();
    d.capacity = r.u64();
    d.count = r.u64();
    return d;
}

inline void write_desc(ByteWriter& w, const RadTableDesc& d) {
    w.u64(d.p_data);
    w.u64(d.size);
    w.u64(d.p_allocator);
    w.u32(d.alignment);
    w.u32(d.flags);
    w.u64(d.grow_chunk);
    w.u64(d.capacity);
    w.u64(d.count);
}

// LAW D1. `size` is the MEMORY-BLOCK size, so the element stride divides `capacity`, not `count`.
// The count form closed 14/14 CR15SyncGrabCRWin10 files and round-tripped 0 of them.
inline bool entry_size_of(const RadTableDesc& d, std::uint64_t& out) noexcept {
    if (d.capacity == 0 || d.size % d.capacity != 0) return false;
    out = d.size / d.capacity;
    return true;
}

// LAW D2. The payload floor is max(desc.alignment, alignof(T)) — 8 for symbols and records, 4 for
// C3Vector/COBB/CSphere/float, 1 for a CString's chars. A universal 8-byte floor corrupts 10 files
// in the Class-A corpus, and it is LATENT: it only shows up where such a table is non-empty.
inline std::size_t payload_align(const RadTableDesc& d, std::uint32_t elem_align) noexcept {
    // An EMPTY table consumes nothing AND applies no alignment: InspectTable<> returns before the
    // align step. Aligning unconditionally corrupts CR15NetRewardItemCRWin10.
    if (d.count == 0) return 1;
    return d.alignment > elem_align ? d.alignment : elem_align;
}

inline std::size_t align_up(std::size_t cursor, std::size_t alignment) noexcept {
    if (alignment <= 1) return cursor;
    const std::size_t over = cursor % alignment;
    return over == 0 ? cursor : cursor + (alignment - over);
}

// A descriptor read off disk that does not look like one is a hard error, not a zero-filled default:
// a codec that keeps parsing past a bad descriptor produces a model that re-authors to different
// bytes and the failure surfaces as a wrong file rather than as a diagnostic.
inline bool desc_is_plausible(const RadTableDesc& d) noexcept {
    if (d.p_data != 0 || d.p_allocator != 0 || d.flags != 1) return false;
    if (d.capacity < d.count) return false;
    if (d.capacity == 0) return d.size == 0 && d.count == 0;
    return d.size % d.capacity == 0;
}

}  // namespace echo::codec_bytes
