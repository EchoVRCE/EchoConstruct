#pragma once

// The byte-level codec header namespace. layers.txt forbids `codec_bytes/*` to every module except
// `codecs`; the `firewall` gate enforces it on the include graph. Attempt #2's decoder library was
// imported in 183 files across 23 packages, reaching core/ and model/. This directory is the
// physical boundary that makes that unrepresentable.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace echo::codec_bytes {

// A bounds-checked cursor over a resource file. Every read is checked and a failed read latches the
// reader into an error state rather than returning a default: a codec that keeps decoding past the
// end of its buffer produces a model that round-trips to different bytes, and the failure has to
// surface as a Blocking diagnostic rather than as silent zeros.
class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}
    explicit ByteReader(std::span<const std::uint8_t> bytes) noexcept
        : data_(bytes.data()), size_(bytes.size()) {}

    std::size_t remaining() const noexcept { return failed_ ? 0 : size_ - cursor_; }
    std::size_t position() const noexcept { return cursor_; }
    std::size_t size() const noexcept { return size_; }
    bool        failed() const noexcept { return failed_; }
    const char* error() const noexcept { return error_; }

    bool seek(std::size_t offset) noexcept {
        if (offset > size_) return fail("seek past end of buffer");
        cursor_ = offset;
        return true;
    }
    bool skip(std::size_t count) noexcept { return seek_relative(count); }

    template <class T>
    T read() noexcept {
        static_assert(std::is_trivially_copyable_v<T>, "raw reads are for trivially copyable types");
        T value{};
        if (!take(&value, sizeof(T))) return T{};
        return value;
    }

    std::uint8_t  u8()  noexcept { return read<std::uint8_t>(); }
    std::uint16_t u16() noexcept { return read<std::uint16_t>(); }
    std::uint32_t u32() noexcept { return read<std::uint32_t>(); }
    std::uint64_t u64() noexcept { return read<std::uint64_t>(); }
    std::int32_t  i32() noexcept { return read<std::int32_t>(); }
    float         f32() noexcept { return read<float>(); }

    std::vector<std::uint8_t> bytes(std::size_t count) {
        std::vector<std::uint8_t> out(count);
        if (count != 0 && !take(out.data(), count)) out.clear();
        return out;
    }

    // A view over the buffer, valid as long as the caller's buffer is. Used where a payload is
    // handed straight to a sub-decoder without a copy.
    std::span<const std::uint8_t> view(std::size_t offset, std::size_t count) noexcept {
        if (offset > size_ || size_ - offset < count) {
            fail("view outside buffer");
            return {};
        }
        return {data_ + offset, count};
    }

    bool fail(const char* why) noexcept {
        if (!failed_) {
            failed_ = true;
            error_ = why;
        }
        return false;
    }

private:
    bool seek_relative(std::size_t count) noexcept {
        if (failed_) return false;
        if (size_ - cursor_ < count) return fail("skip past end of buffer");
        cursor_ += count;
        return true;
    }

    bool take(void* dst, std::size_t count) noexcept {
        if (failed_) return false;
        if (size_ - cursor_ < count) return fail("read past end of buffer");
        std::memcpy(dst, data_ + cursor_, count);
        cursor_ += count;
        return true;
    }

    const std::uint8_t* data_{};
    std::size_t size_{};
    std::size_t cursor_{};
    bool failed_{false};
    const char* error_{""};
};

}  // namespace echo::codec_bytes
