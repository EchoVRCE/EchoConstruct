#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/key_text.hpp>

#include <echo/foundation/keys.hpp>
#include <echo/foundation/stream_sinks.hpp>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <ostream>
#include <streambuf>

// The spelling is written by operator<< into a std::ostream&, and a HexKey's path, command line and map-scoped name
// stream through it. KeyText's compares and hash read the same bytes with no stream and no allocation: a u64 key's
// digits are key_width and key_nibble for all of them. key_spelling alone prints the same digits with snprintf.

namespace echo::foundation {

namespace {

// The longest spelling: a 7-character prefix, 32 bytes as 64 digits, a 7-character suffix.
constexpr std::size_t kMaxSpelling = 7 + 64 + 7;

std::string_view affix_view(const Affix& affix) noexcept { return {affix.text, affix.len}; }

int digits_needed(u64 value) noexcept {
    int needed = 1;
    while (needed < 16 && (value >> (4 * needed)) != 0) ++needed;
    return needed;
}

// A spelling into a fixed array: no allocation, so the noexcept members cannot throw.
class FixedSink : public std::streambuf {
public:
    FixedSink() noexcept { reset(); }
    void             reset() noexcept { setp(text_.data(), text_.data() + text_.size()); }
    std::string_view written() const noexcept { return {pbase(), static_cast<std::size_t>(pptr() - pbase())}; }

private:
    std::array<char, kMaxSpelling> text_{};
};

struct Spelled {
    FixedSink    sink;
    std::ostream out{&sink};
    explicit Spelled(const HexKey& key) { out << key; }
    std::string_view view() const noexcept { return sink.written(); }
};

// snprintf's "%0<digits>llx": at least `digits` digits; none given, as many as the value needs.
inline int key_width(u64 value, const HexSpec& spec) noexcept { return std::max<int>(digits_needed(value), spec.digits); }

inline unsigned key_nibble(u64 value, int width, int i) noexcept {
    return static_cast<unsigned>((value >> (4 * (width - 1 - i))) & 0xF);
}

inline int digit_value(char c, bool upper) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    const char first = upper ? 'A' : 'a';
    if (c >= first && c <= first + 5) return 10 + (c - first);
    return -1;
}

}  // namespace

HexKey::HexKey(u64 value, HexSpec spec) noexcept : value_(value), spec_(spec) {
    assert(spec_.digits <= 16 && "a u64 spelling has at most 16 digits");
    spec_.digits = std::min<u8>(spec_.digits, 16);
}

std::optional<HexKey> HexKey::bytes(std::span<const u8> bytes, HexSpec spec) noexcept {
    // An empty span is refused too: len_ == 0 marks the u64 form, so it would spell as the number 0.
    if (bytes.empty() || bytes.size() > 32 || spec.digits != 0) return std::nullopt;
    HexKey key(0, spec);
    std::copy(bytes.begin(), bytes.end(), key.bytes_.begin());
    key.len_ = static_cast<u8>(bytes.size());
    return key;
}

u64 HexKey::value() const noexcept { return len_ == 0 ? value_ : 0; }

bool HexKey::is_bytes() const noexcept { return len_ != 0; }

bool operator==(const HexKey& a, const HexKey& b) noexcept {
    if (!(a.spec_ == b.spec_) || a.len_ != b.len_) return false;
    if (a.len_ == 0) return a.value_ == b.value_;
    return std::equal(a.bytes_.begin(), a.bytes_.begin() + a.len_, b.bytes_.begin());
}

std::filesystem::path operator/(const std::filesystem::path& dir, const HexKey& key) {
    return dir / std::filesystem::path(Spelled(key).view());   // ASCII only, so no code page is involved
}

namespace {

// The digit goes straight into the stream: the table never lands in a variable the scanner would follow.
void put_digit(std::ostream& out, bool upper, unsigned nibble) {
    out << (upper ? "0123456789ABCDEF"[nibble] : "0123456789abcdef"[nibble]);
}

}  // namespace

// A u64 key's digits are key_width and key_nibble, which KeyText's compares and hash read too; a bytes key spells two
// digits a byte.
std::ostream& operator<<(std::ostream& out, const HexKey& key) {
    const bool upper = key.spec_.upper;
    out << affix_view(key.spec_.prefix);
    if (key.len_ != 0) {
        for (u8 i = 0; i < key.len_; ++i) {
            put_digit(out, upper, key.bytes_[i] >> 4);
            put_digit(out, upper, key.bytes_[i] & 0xF);
        }
    } else {
        const int width = key_width(key.value_, key.spec_);
        for (int i = 0; i < width; ++i) put_digit(out, upper, key_nibble(key.value_, width, i));
    }
    return out << affix_view(key.spec_.suffix);
}

// One returned snprintf, so the scanner takes key_spelling as a hex helper and judges each call where its text lands
// (FWR-127). An if/else with one snprintf per branch is judged at the literal instead. A bytes key has no printf form.
std::string key_spelling(const HexKey& key) {
    if (key.len_ != 0) return std::string(Spelled(key).view());
    const std::string_view prefix = affix_view(key.spec_.prefix), suffix = affix_view(key.spec_.suffix);
    char                   text[kMaxSpelling + 1];
    std::snprintf(text, sizeof text, key.spec_.upper ? "%.*s%0*llX%.*s" : "%.*s%0*llx%.*s", static_cast<int>(prefix.size()),
                  prefix.data(), static_cast<int>(key.spec_.digits), static_cast<unsigned long long>(key.value_),
                  static_cast<int>(suffix.size()), suffix.data());
    return text;
}

// Exactly the spelling HexKey(v, spec) makes, so a token parses back only in the form its writer used.
std::optional<u64> parse_hex(std::string_view text, HexSpec spec) noexcept {
    const std::string_view prefix = affix_view(spec.prefix), suffix = affix_view(spec.suffix);
    if (!text.starts_with(prefix) || !text.substr(prefix.size()).ends_with(suffix)) return std::nullopt;
    const std::string_view digits = text.substr(prefix.size(), text.size() - prefix.size() - suffix.size());
    const std::size_t      width  = std::min<std::size_t>(spec.digits, 16);
    if (digits.empty() || digits.size() > 16 || digits.size() < width) return std::nullopt;
    if (digits.size() > std::max<std::size_t>(width, 1) && digits.front() == '0') return std::nullopt;
    u64 value = 0;
    for (const char c : digits) {
        const int d = digit_value(c, spec.upper);
        if (d < 0) return std::nullopt;
        value = (value << 4) | static_cast<u64>(d);
    }
    return value;
}

// The command-line form of a key: its ASCII spelling, widened.
void CommandLine::add(const HexKey& key) {
    const Spelled      spelled(key);
    const std::wstring wide(spelled.view().begin(), spelled.view().end());
    add(std::wstring_view(wide));
}

namespace {

std::size_t key_size(u64 value, const HexSpec& spec) noexcept {
    return spec.prefix.len + static_cast<std::size_t>(key_width(value, spec)) + spec.suffix.len;
}

// True when `text`, already key_size long, is exactly HexKey(value, spec)'s spelling: parsed back, never spelled.
bool spells_key(std::string_view text, u64 value, const HexSpec& spec) noexcept {
    const std::string_view prefix = affix_view(spec.prefix), suffix = affix_view(spec.suffix);
    if (!text.starts_with(prefix) || !text.ends_with(suffix)) return false;
    u64 parsed = 0;
    for (const char c : text.substr(prefix.size(), text.size() - prefix.size() - suffix.size())) {
        const int d = digit_value(c, spec.upper);
        if (d < 0) return false;
        parsed = (parsed << 4) | static_cast<u64>(d);
    }
    return parsed == value;
}

constexpr std::size_t kFnvBasis = 14695981039346656037ull, kFnvPrime = 1099511628211ull;

std::size_t fnv1a_hash(std::size_t h, std::string_view bytes) noexcept {
    for (const char c : bytes) h = (h ^ static_cast<unsigned char>(c)) * kFnvPrime;
    return h;
}

// One spelled byte, named without spelling it: a literal (text or affix) byte, or a key digit as nibble and case.
struct SpelledByte {
    char     literal = 0;
    unsigned nibble  = 0;
    bool     digit   = false;
    bool     upper   = false;
};

inline bool same_byte(const SpelledByte& x, const SpelledByte& y) noexcept {
    if (x.digit && y.digit) return x.nibble == y.nibble && (x.nibble < 10 || x.upper == y.upper);
    if (!x.digit && !y.digit) return x.literal == y.literal;
    const SpelledByte& d = x.digit ? x : y;
    return digit_value((x.digit ? y : x).literal, d.upper) == static_cast<int>(d.nibble);
}

inline std::size_t fnv1a_hash(std::size_t h, unsigned char byte) noexcept { return (h ^ byte) * kFnvPrime; }

// The digit's character goes straight into the hash, from the tables put_digit streams.
inline std::size_t fnv1a_hash(std::size_t h, const SpelledByte& b) noexcept {
    if (!b.digit) return fnv1a_hash(h, static_cast<unsigned char>(b.literal));
    return fnv1a_hash(h, static_cast<unsigned char>(b.upper ? "0123456789ABCDEF"[b.nibble] : "0123456789abcdef"[b.nibble]));
}

// A key's spelled bytes by index, from its fields with no stream and no buffer: its affixes around a u64's key_width
// digits (key_nibble) or two digits a byte.
class KeyBytes {
public:
    KeyBytes(u64 value, const HexSpec& spec) noexcept : value_(value), spec_(spec), digits_(key_width(value, spec)) {}
    KeyBytes(std::span<const u8> bytes, const HexSpec& spec) noexcept
        : bytes_(bytes), spec_(spec), digits_(2 * static_cast<int>(bytes.size())) {}

    std::size_t size() const noexcept { return spec_.prefix.len + static_cast<std::size_t>(digits_) + spec_.suffix.len; }
    SpelledByte operator[](std::size_t j) const noexcept {
        const std::size_t pre = spec_.prefix.len, digits = static_cast<std::size_t>(digits_);
        if (j < pre) return {.literal = spec_.prefix.text[j]};
        if (j >= pre + digits) return {.literal = spec_.suffix.text[j - pre - digits]};
        const std::size_t i = j - pre;
        const unsigned    nibble =
            bytes_.empty() ? key_nibble(value_, digits_, static_cast<int>(i))
                           : static_cast<unsigned>(i % 2 == 0 ? bytes_[i / 2] >> 4 : bytes_[i / 2] & 0xF);
        return {.nibble = nibble, .digit = true, .upper = spec_.upper};
    }

private:
    u64                 value_ = 0;
    std::span<const u8> bytes_;   // empty: the u64 form
    HexSpec             spec_;
    int                 digits_;
};

// A HexKey's KeyBytes, from the fields its members and friends pass: len == 0 is the u64 form.
KeyBytes key_bytes(u64 value, const std::array<u8, 32>& bytes, u8 len, const HexSpec& spec) noexcept {
    return len == 0 ? KeyBytes(value, spec) : KeyBytes(std::span<const u8>(bytes.data(), len), spec);
}

}  // namespace

// A KeyText's spelled bytes, front to back, with no stream and no buffer: text parts as stored, keys as KeyBytes.
class KeyTextCursor {
public:
    explicit KeyTextCursor(const KeyText& text) noexcept : text_(&text) { load(); }

    SpelledByte next() noexcept {   // the caller reads at most spelled_size() bytes
        while (at_ == size_) {
            ++part_;
            at_ = 0;
            load();
        }
        const std::size_t j = at_++;
        if (part_ % 2 == 0) return {.literal = segment_[j]};
        // KeyBytes' u64 indexing, inlined here: a KeyBytes member per key doubled hash() (62 to 144 ns in the bench).
        const KeyText::Slot& s   = text_->slot(part_ / 2);
        const std::size_t    pre = s.spec.prefix.len, digits = size_ - pre - s.spec.suffix.len;
        if (j < pre) return {.literal = s.spec.prefix.text[j]};
        if (j >= pre + digits) return {.literal = s.spec.suffix.text[j - pre - digits]};
        return {.nibble = key_nibble(s.value, static_cast<int>(digits), static_cast<int>(j - pre)), .digit = true,
                .upper = s.spec.upper};
    }

private:
    // Part 2i is segment(i) and part 2i + 1 is key i.
    void load() noexcept {
        if (part_ % 2 == 0) {
            segment_ = text_->segment(part_ / 2);
            size_    = segment_.size();
        } else {
            size_ = key_size(text_->slot(part_ / 2).value, text_->slot(part_ / 2).spec);
        }
    }

    const KeyText*   text_;   // a pointer so a cursor can be saved and restored (glob_match's backtrack)
    std::size_t      part_ = 0, at_ = 0, size_ = 0;
    std::string_view segment_;
};

KeyText::KeyText(std::string form) : text_(std::move(form)) {}
KeyText::KeyText(std::string_view form) : text_(form) {}
KeyText::KeyText(const char* form) : text_(form) {}
KeyText::KeyText(std::string_view prefix, const HexKey& hex, IdKind kind) : text_(prefix) { key(hex, kind); }

KeyText& KeyText::text(std::string_view part) {
    text_.append(part);
    return *this;
}

KeyText& KeyText::key(const HexKey& hex, IdKind kind) {
    assert(!hex.is_bytes() && "a KeyText holds u64-form keys only");
    const Slot s{hex.value_, hex.spec_, kind, static_cast<u32>(text_.size())};
    if (first_.at == kNoKey) first_ = s;
    else more_.push_back(s);
    return *this;
}

KeyText& KeyText::append(const KeyText& other) {
    if (&other == this) return append(KeyText(other));
    other.for_each_part([&](const Part& p) {
        if (p.is_key) key(HexKey(p.value, p.spec), p.kind);
        else text(p.text);
    });
    return *this;
}

bool KeyText::empty() const noexcept { return text_.empty() && !keyed(); }

std::optional<std::string_view> KeyText::text_form() const noexcept {
    if (keyed()) return std::nullopt;
    return std::string_view(text_);
}

std::string_view KeyText::segment(std::size_t i) const noexcept {
    const std::size_t begin = i == 0 ? 0 : slot(i - 1).at;
    const std::size_t end   = i < key_count() ? slot(i).at : text_.size();
    return std::string_view(text_).substr(begin, end - begin);
}

std::size_t KeyText::spelled_size() const noexcept {
    std::size_t size = text_.size();
    for (std::size_t i = 0; i < key_count(); ++i) size += key_size(slot(i).value, slot(i).spec);
    return size;
}

bool KeyText::spells(std::string_view spelling) const noexcept {
    if (!keyed()) return spelling == text_;
    if (spelling.size() != spelled_size()) return false;
    std::size_t at = 0;
    for (std::size_t i = 0;; ++i) {
        const std::string_view seg = segment(i);
        if (spelling.substr(at, seg.size()) != seg) return false;
        at += seg.size();
        if (i == key_count()) return true;
        const Slot&       s = slot(i);
        const std::size_t n = key_size(s.value, s.spec);
        if (!spells_key(spelling.substr(at, n), s.value, s.spec)) return false;
        at += n;
    }
}

bool KeyText::starts_with(std::string_view spelling) const noexcept {
    if (!keyed()) return std::string_view(text_).starts_with(spelling);
    std::size_t at = 0;
    for (std::size_t i = 0;; ++i) {
        const std::string_view seg  = segment(i);
        const std::size_t      left = spelling.size() - at;
        if (left <= seg.size()) return seg.starts_with(spelling.substr(at));
        if (spelling.substr(at, seg.size()) != seg) return false;
        at += seg.size();
        if (i == key_count()) return false;
        const Slot&       s = slot(i);
        const std::size_t n = key_size(s.value, s.spec);
        if (spelling.size() - at < n) {   // the spelling ends inside key i: compare its first bytes
            KeyTextCursor bytes(*this);
            for (std::size_t skipped = 0; skipped < at; ++skipped) bytes.next();
            for (const char c : spelling.substr(at))
                if (!same_byte(bytes.next(), {.literal = c})) return false;
            return true;
        }
        if (!spells_key(spelling.substr(at, n), s.value, s.spec)) return false;
        at += n;
    }
}

namespace {

inline char folded(char c) noexcept { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

inline char folded(const SpelledByte& b) noexcept {
    return b.digit ? "0123456789abcdef"[b.nibble] : folded(b.literal);
}

}  // namespace

// The agent's glob (where.cpp's glob_match) over the folded spelled bytes: on a mismatch after a '*', the star
// takes one more byte and the match resumes from the cursor saved there.
bool KeyText::glob_match(std::string_view pattern) const noexcept {
    const std::size_t size = spelled_size();
    KeyTextCursor     bytes(*this), resume(*this);
    std::size_t       pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
    char              t       = 0;
    bool              fetched = false;   // t holds byte ti, and bytes stands after it
    while (ti < size) {
        if (!fetched) {
            t       = folded(bytes.next());
            fetched = true;
        }
        if (pi < pattern.size() && (pattern[pi] == '?' || folded(pattern[pi]) == t)) {
            ++pi, ++ti;
            fetched = false;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star   = pi++;
            mark   = ti;
            resume = bytes;
        } else if (star != std::string_view::npos) {
            pi      = star + 1;
            ti      = ++mark;
            bytes   = resume;
            fetched = false;
            if (ti < size) resume.next();
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*') ++pi;
    return pi == pattern.size();
}

bool HexKey::spells(std::string_view text) const noexcept {
    const KeyBytes key = key_bytes(value_, bytes_, len_, spec_);
    if (text.size() != key.size()) return false;
    for (std::size_t j = 0; j < text.size(); ++j)
        if (!same_byte(key[j], {.literal = text[j]})) return false;
    return true;
}

bool HexKey::spelled_contains(std::string_view needle) const noexcept {
    const KeyBytes key = key_bytes(value_, bytes_, len_, spec_);
    for (std::size_t at = 0; at + needle.size() <= key.size(); ++at) {
        std::size_t j = 0;
        while (j < needle.size() && same_byte(key[at + j], {.literal = needle[j]})) ++j;
        if (j == needle.size()) return true;
    }
    return false;
}

std::size_t KeyText::hash() const noexcept {
    if (!keyed()) return fnv1a_hash(kFnvBasis, text_);
    std::size_t   h = kFnvBasis;
    KeyTextCursor bytes(*this);
    for (std::size_t n = spelled_size(); n != 0; --n) h = fnv1a_hash(h, bytes.next());
    return h;
}

std::size_t KeyTextHash::operator()(std::string_view spelling) const noexcept { return fnv1a_hash(kFnvBasis, spelling); }

bool operator==(const KeyText& a, const KeyText& b) noexcept {
    if (!b.keyed()) return a.spells(b.text_);
    if (!a.keyed()) return b.spells(a.text_);
    if (a.text_ == b.text_ && a.more_.size() == b.more_.size()) {
        // Same text, key places and specs: the first differing value at an unchanged width spells other digits in the
        // same place. A changed width shifts the rest, so the byte walk below decides.
        std::size_t i = 0;
        for (; i < a.key_count(); ++i) {
            const KeyText::Slot &x = a.slot(i), &y = b.slot(i);
            if (x.at != y.at || !(x.spec == y.spec)) break;
            if (x.value != y.value) {
                if (key_size(x.value, x.spec) == key_size(y.value, y.spec)) return false;
                break;
            }
        }
        if (i == a.key_count()) return true;
    }
    const std::size_t size = a.spelled_size();
    if (size != b.spelled_size()) return false;
    // Different parts can spell the same bytes ("0x" + kHex16 and k0xHex16): walk both spellings side by side.
    KeyTextCursor x(a), y(b);
    for (std::size_t n = size; n != 0; --n)
        if (!same_byte(x.next(), y.next())) return false;
    return true;
}

std::filesystem::path file_in(const std::filesystem::path& dir, const KeyText& name) {
    std::string spelled;
    name.for_each_part([&](const KeyText::Part& p) {
        if (p.is_key) spelled.append(Spelled(HexKey(p.value, p.spec)).view());
        else spelled.append(p.text);
    });
    return dir / std::filesystem::path(spelled);
}

}  // namespace echo::foundation

namespace echo::keys {

// Here, not in keys.cpp, so the K spelling never leaves hex_key.cpp: the local name streams through operator<<.
Result<MapScopedKey> map_scoped(std::string_view map_name, std::string_view prefix, const foundation::HexKey& key,
                                std::string_view suffix) {
    const foundation::Spelled spelled(key);
    std::string               local;
    local.reserve(prefix.size() + spelled.view().size() + suffix.size());
    local.append(prefix).append(spelled.view()).append(suffix);
    return map_scoped(map_name, local);
}

}  // namespace echo::keys

// Equal keys spell the same text (operator== compares spec, form and digits), so FNV-1a of the spelled bytes is a sound
// hash; it equals KeyTextHash of the spelling.
std::size_t std::hash<echo::foundation::HexKey>::operator()(const echo::foundation::HexKey& key) const noexcept {
    namespace fdn = echo::foundation;
    const fdn::KeyBytes spelled = fdn::key_bytes(key.value_, key.bytes_, key.len_, key.spec_);
    std::size_t         h       = fdn::kFnvBasis;
    for (std::size_t j = 0; j < spelled.size(); ++j) h = fdn::fnv1a_hash(h, spelled[j]);
    return h;
}
