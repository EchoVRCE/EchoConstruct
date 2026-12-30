#pragma once
// ClipboardData without ImGui (FWR-140 M2): shell-ui builds the payload and hands it to a ClipboardTransport, and
// only kit::SetClipboard (app/ui_kit.cpp) reads it.
#include <cstddef>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>

namespace echo::shell {

// What an explicit copy action puts on the clipboard: data the user pastes elsewhere, like file content, never drawn
// (FWR-100), so it may carry an id. FWR-103: opaque, with no conversion and no accessor; kit::SetClipboard is the one
// reader.
class ClipboardData;
namespace kit { void SetClipboard(const ClipboardData& data); }
namespace detail {
class AppendToString : public std::streambuf {
public:
    explicit AppendToString(std::string& out) noexcept : out_(out) {}

protected:
    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) out_.push_back(traits_type::to_char_type(ch));
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        out_.append(s, static_cast<std::size_t>(n));
        return n;
    }

private:
    std::string& out_;
};
}  // namespace detail

class ClipboardData {
public:
    explicit ClipboardData(std::string_view text) : text_(text) {}
    // The opaque payload from a writer (row 105): write(std::ostream&) fills the kit-internal buffer directly.
    template <class Write>
    static ClipboardData written(Write&& write) {
        ClipboardData data{std::string_view{}};
        detail::AppendToString buffer(data.text_);
        std::ostream out(&buffer);
        std::forward<Write>(write)(out);
        return data;
    }

private:
    friend void kit::SetClipboard(const ClipboardData& data);
    std::string text_;
};

}  // namespace echo::shell
