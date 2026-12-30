#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace echo::codec_bytes {

// The append-only side of a codec. It grows a buffer and can patch a previously reserved slot,
// which is what a descriptor whose payload offset is only known once the payload is emitted needs.
class ByteWriter {
public:
    std::size_t size() const noexcept { return buffer_.size(); }
    std::span<const std::uint8_t> bytes() const noexcept { return buffer_; }
    std::vector<std::uint8_t> take() noexcept { return std::move(buffer_); }

    template <class T>
    void put(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>, "raw writes are for trivially copyable types");
        const auto* src = reinterpret_cast<const std::uint8_t*>(&value);
        buffer_.insert(buffer_.end(), src, src + sizeof(T));
    }

    void u8(std::uint8_t v) { put(v); }
    void u16(std::uint16_t v) { put(v); }
    void u32(std::uint32_t v) { put(v); }
    void u64(std::uint64_t v) { put(v); }
    void i32(std::int32_t v) { put(v); }
    void f32(float v) { put(v); }

    void raw(std::span<const std::uint8_t> src) {
        buffer_.insert(buffer_.end(), src.begin(), src.end());
    }
    void zeros(std::size_t count) { buffer_.insert(buffer_.end(), count, std::uint8_t{0}); }

    // LAW D2 (04 §4.2.0): a payload is aligned up to max(desc.alignment, alignof(T)) — 4 for
    // CTable<COBB>/<CSphere>/<C3Vector>/<float>, 1 for a CString's char payload. A universal 8-byte
    // floor fails 10 files in the Class-A corpus, and it is latent rather than loud: it passes on
    // any corpus where the tables that would exercise it are empty.
    void align_to(std::size_t alignment) {
        if (alignment <= 1) return;
        const std::size_t over = buffer_.size() % alignment;
        if (over != 0) zeros(alignment - over);
    }

    std::size_t reserve_slot(std::size_t count) {
        const std::size_t at = buffer_.size();
        zeros(count);
        return at;
    }

    template <class T>
    void patch(std::size_t offset, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>, "raw writes are for trivially copyable types");
        if (offset + sizeof(T) > buffer_.size()) return;
        std::memcpy(buffer_.data() + offset, &value, sizeof(T));
    }

private:
    std::vector<std::uint8_t> buffer_;
};

}  // namespace echo::codec_bytes
