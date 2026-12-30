#pragma once
// Machine text that may hold keys (FW-HEXFIX F6, plan 3.0): literal text parts and key parts in spelling order
// ("mat:"+key; actor key|"|"|key|"|"|name; a mode stamp), or a form read back from a file or from the agent as plain
// text. Never user text. There is NO way out to text: no operator<<, no operator/, no conversion, and no accessor that
// hands out key bytes. A key part leaves only as numbers, which a writer re-wraps as HexKey(value, spec). Bodies are
// in hex_key.cpp, the spelling home.

#include <concepts>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <echo/foundation/hex_key.hpp>

namespace echo::foundation {

class KeyText;
// Text a KeyText compares with by spelling: std::string, std::string_view, a literal, never a KeyText.
template <class T>
concept PlainText = std::convertible_to<const T&, std::string_view> && !std::same_as<std::remove_cvref_t<T>, KeyText>;

class KeyText {
public:
    struct Part {                         // one part, in spelling order
        std::string_view text;            // a text part ("" for a key part)
        bool             is_key = false;
        u64              value  = 0;      // a key part: spell it only as HexKey(value, spec)
        HexSpec          spec   = kHex16;
        IdKind           kind   = IdKind::Object;
    };

    KeyText() = default;
    KeyText(const KeyText&)            = default;
    KeyText& operator=(const KeyText&) = default;
    // A moved-from KeyText is empty: the implicit move copied first_, leaving a key placed past the moved-out text.
    KeyText(KeyText&& other) noexcept
        : text_(std::move(other.text_)), first_(std::exchange(other.first_, Slot{})), more_(std::move(other.more_)) {
        other.text_.clear();
        other.more_.clear();
    }
    KeyText& operator=(KeyText&& other) noexcept {
        if (this == &other) return *this;
        text_  = std::move(other.text_);
        first_ = std::exchange(other.first_, Slot{});
        more_  = std::move(other.more_);
        other.text_.clear();
        other.more_.clear();
        return *this;
    }
    KeyText(std::string text);         // NOLINT(google-explicit-constructor): a text form (a file, the agent, "a:12")
    KeyText(std::string_view text);       // NOLINT(google-explicit-constructor)
    KeyText(const char* text);            // NOLINT(google-explicit-constructor)
    KeyText(std::string_view prefix, const HexKey& key, IdKind kind);

    KeyText& text(std::string_view part);
    KeyText& key(const HexKey& key, IdKind kind);   // u64-form keys only; a bytes key debug-asserts
    KeyText& append(const KeyText& other);

    bool        empty() const noexcept;   // spells no bytes
    bool        keyed() const noexcept { return key_count() != 0; }
    std::size_t key_count() const noexcept { return first_.at == kNoKey ? 0 : 1 + more_.size(); }
    u64         key_value(std::size_t i) const noexcept { return slot(i).value; }
    IdKind      key_kind(std::size_t i) const noexcept { return slot(i).kind; }
    // A text form's text; nullopt when keyed(). Every reader decides what a keyed value means (rule E9).
    [[nodiscard]] std::optional<std::string_view> text_form() const noexcept;
    bool        spells(std::string_view text) const noexcept;       // exact compare with the spelled bytes; no allocation
    bool        starts_with(std::string_view text) const noexcept;
    // '*' and '?' over the spelled bytes, both sides ASCII-folded (the agent's field globs); no allocation
    bool        glob_match(std::string_view pattern) const noexcept;
    std::size_t hash() const noexcept;                               // FNV-1a of the spelled bytes; no allocation

    template <class Fn>
    void for_each_part(Fn&& fn) const {   // fn(const Part&), in spelling order; a text part may be empty
        const std::size_t keys = key_count();
        for (std::size_t i = 0; i <= keys; ++i) {
            fn(Part{.text = segment(i)});
            if (i == keys) break;
            const Slot& s = slot(i);
            fn(Part{.is_key = true, .value = s.value, .spec = s.spec, .kind = s.kind});
        }
    }

    friend bool operator==(const KeyText&, const KeyText&) noexcept;   // by spelled bytes
    template <PlainText T>   // a text compare spells; it never builds a KeyText
    friend bool operator==(const KeyText& k, const T& other) noexcept {
        return k.spells(std::string_view(other));
    }

private:
    static constexpr u32 kNoKey = ~u32{0};
    struct Slot {                     // a key part, spelled before text_[at]
        u64     value = 0;
        HexSpec spec  = kHex16;
        IdKind  kind  = IdKind::Object;
        u32     at    = kNoKey;       // first_.at == kNoKey: no key parts at all
    };
    const Slot&      slot(std::size_t i) const noexcept { return i == 0 ? first_ : more_[i - 1]; }
    std::string_view segment(std::size_t i) const noexcept;   // the text before key i; i == key_count(): after the last
    std::size_t      spelled_size() const noexcept;
    friend class KeyTextCursor;

    std::string       text_;      // the text parts, joined
    Slot              first_{};   // the first key part: no heap for an id
    std::vector<Slot> more_;      // key parts past the first (literals, mode stamps); empty for every id
};

// Maps keyed on KeyText find by any PlainText without building one (a std::string or a literal is not ambiguous
// between the KeyText and string_view forms). KeyText(s).hash() == KeyTextHash{}(s).
struct KeyTextHash {
    using is_transparent = void;
    std::size_t operator()(const KeyText& k) const noexcept { return k.hash(); }
    std::size_t operator()(std::string_view text) const noexcept;
    template <PlainText T>
    std::size_t operator()(const T& text) const noexcept { return (*this)(std::string_view(text)); }
};
struct KeyTextEqual {
    using is_transparent = void;
    bool operator()(const KeyText& a, const KeyText& b) const noexcept { return a == b; }
    template <PlainText T>
    bool operator()(const KeyText& a, const T& b) const noexcept { return a.spells(std::string_view(b)); }
    template <PlainText T>
    bool operator()(const T& a, const KeyText& b) const noexcept { return b.spells(std::string_view(a)); }
};

// R7: the one path a KeyText names (dir / its spelled bytes). Its result never becomes text (rule E8).
std::filesystem::path file_in(const std::filesystem::path& dir, const KeyText& name);

}  // namespace echo::foundation

template <>
struct std::hash<echo::foundation::KeyText> {
    std::size_t operator()(const echo::foundation::KeyText& k) const noexcept { return k.hash(); }
};
