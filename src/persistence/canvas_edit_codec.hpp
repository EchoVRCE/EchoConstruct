#pragma once
// U1a: one canvas field edit as the journal and the snapshot store it.
#include <array>
#include <optional>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>

#include <echo/document-model/document.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/work_counters.hpp>
#include "bytes.hpp"

namespace echo::persist {

// The stored form of an element: its symbol as "0x" and 16 lower-case hex digits (18 bytes), as every version wrote it.
// --mutant f6c2-upper spells the digits in upper case, which the byte oracle must catch.
inline void put_canvas_element(std::ostream& out, u64 element) {
    out << foundation::HexKey(element, perf::mutant("f6c2-upper") ? foundation::k0xHex16Up : foundation::k0xHex16);
}

// The spelling lands in a fixed buffer and goes straight on to the byte writer.
class CanvasElementBytes final : public std::streambuf {
public:
    std::string_view written() const noexcept { return {text_.data(), size_}; }

protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        if (size_ == text_.size()) return traits_type::eof();
        text_[size_++] = traits_type::to_char_type(ch);
        return ch;
    }

private:
    std::array<char, 32> text_{};
    std::size_t          size_ = 0;
};

inline void write_canvas_element(ByteWriter& w, u64 element) {
    CanvasElementBytes bytes;
    std::ostream       out(&bytes);
    put_canvas_element(out, element);
    w.str(bytes.written());
}

// nullopt on a truncated row, or on text that is not exactly that spelling of a symbol.
inline std::optional<u64> read_canvas_element(ByteReader& r) {
    const std::string text = r.str();
    if (!r.ok()) return std::nullopt;
    return foundation::parse_hex(text, foundation::k0xHex16);
}

inline void write_canvas_edit(ByteWriter& w, const model::CanvasFieldEdit& e) {
    w.u64v(e.asset);
    write_canvas_element(w, e.element);
    w.str(e.path);
    w.blob(e.value);
    w.u64v(e.source);
}

// False on a truncated row, or one without an element or a path. `element_read` is false when the stored element is
// not a symbol's spelling: the row is damaged, never dropped.
inline bool read_canvas_edit(ByteReader& r, model::CanvasFieldEdit& e, bool& element_read) {
    e.asset = r.u64v();
    const std::optional<u64> element = read_canvas_element(r);
    element_read = element.has_value() || !r.ok();
    e.element = element.value_or(0);
    e.path = r.str();
    e.value = r.blob();
    e.source = r.u64v();
    return r.ok() && element.has_value() && !e.path.empty();
}

}  // namespace echo::persist
