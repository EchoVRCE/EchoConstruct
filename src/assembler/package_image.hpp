#pragma once

// ★★★ THE ONE DEFINITION OF WHAT A PACKAGE'S BYTES ARE.
//
//     `write_package` appends these runs to a file; `Package::content_hash` folds them. Both walk
//     THIS function, so a field cannot enter the shipped file without entering the hash, and a
//     column cannot be dropped from the hash while still shipping. That is the whole point of the
//     arrangement, and it is a repair rather than a tidy-up.
//
// ★★ WHAT IT REPAIRS. `content_hash` used to fold `{type, name, bytes}` per entry plus the payload,
//    and NOT the layout column. Five checks whose entire purpose is "two field-identical Documents
//    emit byte-identical packages" -- canonical-ordering, origin-equivalence,
//    save-load-export-identity, buildplay-identical, identity-isolation -- compare that summary or a
//    payload concatenation derived from it. So a package could ship a DIFFERENT layout column and
//    every one of them stayed green, forever. ★ A DIGEST OF A SUBSET STANDING IN FOR THE ARTIFACT IS
//    NOT A DETERMINISM ORACLE, and the only way to stop that silently recurring is to make the
//    digest and the file the same walk.
//
// ★ NOTHING IS EXCLUDED, AND THE EXCLUSION LIST IS EMPTY ON PURPOSE. There is no timestamp, no build
//   stamp, no ordering nonce and no path anywhere in this image -- every byte below is a function of
//   the Document. If a field is ever added that must be excluded from the hash, it belongs in a
//   stated allowlist HERE with a written reason; an exclusion made silently at either call site puts
//   the defect straight back.

#include <echo/assembler/package.hpp>
#include <echo/codecs/emitters.hpp>

#include <cstddef>
#include <string_view>

namespace echo::package_image {

// The container's on-disk shape, in file order. `sink(ptr, len)` sees each run exactly once and must
// not retain the pointer. Empty runs are not delivered, so a sink never sees a null pointer.
template <class Sink>
void walk(std::span<const Package::IndexEntry> index, std::span<const u8> payload, Sink&& sink) {
    const auto put = [&sink](const void* src, std::size_t n) {
        if (n != 0) sink(static_cast<const u8*>(src), n);
    };
    const char magic[8] = {'E', 'C', 'H', 'O', 'P', 'K', 'G', '1'};
    put(magic, 8);
    const u32 version = 2;
    const auto entry_count = static_cast<u32>(index.size());
    put(&version, 4);
    put(&entry_count, 4);

    // The payload offsets depend on how long the names are, so the index has to be measured before
    // any of it is emitted. An entry is 32 fixed bytes plus its name.
    std::size_t index_bytes = 0;
    for (const Package::IndexEntry& entry : index) {
        index_bytes += 32 + codecs::spec_display_name(entry.layout).size();
    }

    u64 offset = 16 + static_cast<u64>(index_bytes);
    for (const Package::IndexEntry& entry : index) {
        // An unresolvable spec has no name to write. It cannot reach a FILE -- write_package refuses
        // first, by name -- but content_hash is total and still has to fold something, so it folds a
        // zero-length name. Zero length is unambiguous: no roster row is called "".
        const std::string_view spec = codecs::spec_display_name(entry.layout);
        const auto type = static_cast<u64>(entry.type);
        const auto name = static_cast<u64>(entry.name);
        const auto spec_len = static_cast<u32>(spec.size());
        put(&type, 8);
        put(&name, 8);
        put(&entry.bytes, 4);
        put(&offset, 8);
        put(&spec_len, 4);
        put(spec.data(), spec.size());
        offset += entry.bytes;
    }
    put(payload.data(), payload.size());
}

}  // namespace echo::package_image
