#pragma once
// Untrusted Quest input (QUEST_IMPORT_DESIGN §9.4) is read through ByteSource: a bounded, read-only byte range
// over a file or a zip entry. Nothing is ever written beside the input.
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::quest {

struct SourceLimits {                         // the caps; every declared size is checked before allocating
    u64 max_entry_bytes = 4ull << 30;         // one package part / entry
    u64 max_row_bytes   = 512ull << 20;       // one decompressed row
    u64 max_total_bytes = 64ull << 30;        // all bytes inflated in one import
    u32 max_ratio       = 200;                // inflated / stored, per entry and per zstd frame
    u32 max_entries     = 200000;
};

class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual u64 size() const noexcept = 0;
    // Reads min(out.size(), size() - offset) bytes; an offset past size() is refused, never clamped.
    virtual Result<std::size_t> read_at(u64 offset, std::span<u8> out) const = 0;
};

// A file opened read-only; QUEST.SRC.NOT_FOUND, or QUEST.SRC.LIMIT above max_entry_bytes.
Result<std::shared_ptr<ByteSource>> open_file_bytes(const std::filesystem::path&, const SourceLimits&);

// An archive entry name that is safe to compare, or nullopt: empty, absolute, a drive or stream colon, a
// backslash, a control character, an empty, "." or ".." component, a trailing dot or space, or a device name.
// Entry names are never used as paths either way.
std::optional<std::string> safe_entry_name(std::string_view raw);

}  // namespace echo::quest
