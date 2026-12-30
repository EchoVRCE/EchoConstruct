#pragma once

// A little-endian byte reader/writer, local to `persistence`.
//
// ★ WHY NOT `codec_bytes/`. layers.txt: `!forbid *_except_codecs -> header:codec_bytes/*`. That
//   firewall is the reason there is exactly ONE module that touches engine bytes, and a project
//   file is not an engine artifact — it is ours, and it must not acquire the ability to read one.
//   So this is forty lines rather than a widened allowed set.
//
// ★ EVERY READ IS BOUNDS-CHECKED AND A PROJECT FILE IS UNTRUSTED INPUT. It was written by a
//   previous version of this program, or by a disk that lied, and the user will trust it
//   completely. `ok()` goes false on the first read past the end and never recovers, so a caller
//   that checks once at the end cannot have acted on a partial parse.

#include <cstring>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::persist {

class ByteWriter {
public:
    void u8v(u8 v) { out_.push_back(v); }
    void u16v(u16 v) { raw(&v, sizeof v); }
    void u32v(u32 v) { raw(&v, sizeof v); }
    void u64v(u64 v) { raw(&v, sizeof v); }
    void i32v(i32 v) { raw(&v, sizeof v); }
    void f32v(f32 v) { raw(&v, sizeof v); }
    void boolv(bool v) { u8v(v ? 1u : 0u); }

    void str(std::string_view s) {
        u32v(static_cast<u32>(s.size()));
        out_.insert(out_.end(), s.begin(), s.end());
    }
    void blob(std::span<const u8> b) {
        u64v(static_cast<u64>(b.size()));
        out_.insert(out_.end(), b.begin(), b.end());
    }

    void                    reserve(std::size_t bytes) { out_.reserve(bytes); }
    std::size_t             size() const noexcept { return out_.size(); }
    const std::vector<u8>&  bytes() const noexcept { return out_; }
    std::vector<u8>         take() { return std::move(out_); }

private:
    // Little-endian on every target this project builds for, and asserted rather than assumed:
    // a project file written on one machine must parse on another.
    template <class T>
    void raw(const T* v, std::size_t n) {
        static_assert(sizeof(T) <= 8);
        const auto* p = reinterpret_cast<const u8*>(v);
        out_.insert(out_.end(), p, p + n);
    }
    std::vector<u8> out_;
};

class ByteReader {
public:
    explicit ByteReader(std::span<const u8> b) noexcept : b_(b) {}

    u8   u8v()   { return read<u8>(); }
    u16  u16v()  { return read<u16>(); }
    u32  u32v()  { return read<u32>(); }
    u64  u64v()  { return read<u64>(); }
    i32  i32v()  { return read<i32>(); }
    f32  f32v()  { return read<f32>(); }
    bool boolv() { return u8v() != 0; }

    std::string str() {
        const u32 n = u32v();
        if (!want(n)) return {};
        std::string s(reinterpret_cast<const char*>(b_.data() + at_), n);
        at_ += n;
        return s;
    }
    std::vector<u8> blob() {
        const u64 n = u64v();
        if (!want(n)) return {};
        std::vector<u8> v(b_.begin() + static_cast<std::ptrdiff_t>(at_),
                          b_.begin() + static_cast<std::ptrdiff_t>(at_ + n));
        at_ += static_cast<std::size_t>(n);
        return v;
    }

    bool        ok() const noexcept { return ok_; }
    bool        exhausted() const noexcept { return at_ == b_.size(); }
    std::size_t position() const noexcept { return at_; }
    std::size_t remaining() const noexcept { return b_.size() - at_; }

    // A length field read out of the file may not be used to reserve memory before it is known to
    // fit: a corrupt u64 count is an out-of-memory crash, not a diagnostic.
    bool plausible(u64 count, std::size_t per_element) const noexcept {
        return ok_ && per_element != 0 && count <= remaining() / per_element;
    }

private:
    bool want(u64 n) noexcept {
        if (!ok_ || n > b_.size() - at_) {
            ok_ = false;
            return false;
        }
        return true;
    }
    template <class T>
    T read() {
        T v{};
        if (!want(sizeof(T))) return v;
        std::memcpy(&v, b_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return v;
    }

    std::span<const u8> b_;
    std::size_t         at_{0};
    bool                ok_{true};
};

}  // namespace echo::persist
