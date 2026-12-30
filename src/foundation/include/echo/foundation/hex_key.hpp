#pragma once
// The one way to spell a number or bytes as hex (FW-HEXFIX section 1.1). A HexKey is a machine spelling, never user
// text: it converts to no string type, and key_spelling() is the single, scanner-judged text escape.

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::foundation {

struct Affix {   // literal-only: consteval, so no runtime string can make one, and nothing dangles
    char text[8]{};
    u8   len = 0;
    constexpr Affix() = default;
    template <std::size_t N>
    consteval Affix(const char (&s)[N]) : len(static_cast<u8>(N - 1)) {   // NOLINT(google-explicit-constructor)
        static_assert(N >= 1 && N - 1 <= 7, "an Affix holds at most 7 characters");
        for (std::size_t i = 0; i + 1 < N; ++i) text[i] = s[i];
    }
    friend constexpr bool operator==(const Affix&, const Affix&) = default;
};

struct HexSpec {
    u8   digits = 16;      // u64 form: 0 = no padding, else zero-padded width 1..16. Bytes form: must be 0
    bool upper  = false;   // also governs the bytes form
    Affix prefix{}, suffix{};
    friend constexpr bool operator==(const HexSpec&, const HexSpec&) = default;
};

// The ONLY runtime-built spec (row 101's "%0*llx").
constexpr HexSpec with_digits(HexSpec s, u8 digits) noexcept {
    s.digits = digits;
    return s;
}

// The named spec registry. Every spec a row uses is here and in the golden table (2.4). Rule E4 bans HexSpec{...}
// elsewhere. A packet that finds a format not listed asks P0b, which adds the constant and its golden row.
inline constexpr HexSpec kHex16{};                                   // "%016llx"
inline constexpr HexSpec kHex16Up{16, true};                         // "%016llX"
inline constexpr HexSpec k0xHex16{16, false, "0x"};                  // "0x%016llx"
inline constexpr HexSpec k0xHex16Up{16, true, "0x"};                 // "0x%016llX"
inline constexpr HexSpec kHexShort{0};                               // "%llx"
inline constexpr HexSpec k0xHexShort{0, false, "0x"};                // "0x%llx", base of row 101's with_digits
inline constexpr HexSpec kHex8{8};                                   // "%08x"
inline constexpr HexSpec k0xHex8{8, false, "0x"};                    // "0x%08x" (row 31)
inline constexpr HexSpec kStemBin{16, true, "0x", ".bin"};           // "0x%016llX.bin" (rows 9, 30, 63, 78, 99)
inline constexpr HexSpec kStock16{16, false, "stock_"};              // row 19
inline constexpr HexSpec kActor16{16, false, "actor:"};              // row 52
inline constexpr HexSpec kRecipePng{16, false, "recipe-", ".png"};   // row 79
inline constexpr HexSpec kLayersPng{16, false, "layers_", ".png"};   // FWR-121, material_composite.cpp:594
inline constexpr HexSpec kOracleTxt{16, false, "oracle_", ".txt"};   // row 102
inline constexpr HexSpec kGraph16{16, false, "", ".graph"};          // row 103
inline constexpr HexSpec kLiftFile{16, false, "_", ".lift"};         // stock_lift.cpp: "<sha256>_%016llx.lift"
inline constexpr HexSpec kBytes{0};                                  // bytes, 2 lower digits each
inline constexpr HexSpec kBytesUp{0, true};                          // bytes, upper
inline constexpr HexSpec kBakeL{0, false, "L-"};                     // row 33
inline constexpr HexSpec kBakeP{0, false, "P-"};                     // row 33
inline constexpr HexSpec kPctByte{0, true, "%"};                     // row 74: "%%%02X" per byte

class HexKey {   // a machine spelling of a number or of bytes; never user text
public:
    explicit HexKey(u64 value, HexSpec spec = kHex16) noexcept;   // digits > 16: debug assert, clamped to 16
    // nullopt if size > 32 or spec.digits != 0
    static std::optional<HexKey> bytes(std::span<const u8> bytes, HexSpec spec = kBytes) noexcept;
    u64  value() const noexcept;   // 0 for a bytes key
    bool is_bytes() const noexcept;
    bool spells(std::string_view text) const noexcept;               // exact compare with a stored token
    bool spelled_contains(std::string_view needle) const noexcept;   // row 72: search text against the spelling
    friend bool operator==(const HexKey&, const HexKey&) noexcept;   // spec, form, len, then value or the first len bytes
    friend std::filesystem::path operator/(const std::filesystem::path& dir, const HexKey& key);
    friend std::ostream& operator<<(std::ostream& out, const HexKey& key);
    friend std::string key_spelling(const HexKey& key);

private:
    friend class KeyText;
    friend struct std::hash<HexKey>;   // hashes the spelled bytes from the fields, with no stream
    std::array<u8, 32> bytes_{};   // zero-filled always
    u64     value_ = 0;
    u8      len_   = 0;            // len_ == 0: u64 form
    HexSpec spec_{};
};

// THE one text escape. It is a hex helper (returns an snprintf buffer), so the scanner judges every call: drawn or
// stored as a member is a hit in shell-ui and a new blind entry elsewhere (guard 5.2). Legal only into a scanner sink
// or an FWR-98 id field.
std::string key_spelling(const HexKey& key);
std::optional<u64> parse_hex(std::string_view text, HexSpec spec = kHex16) noexcept;

// A string stream would turn a key into hex text, so streaming one there does not compile (FWR-139). These beat the
// std::ostream& friend on the derived type, whatever spells the HexKey operand.
template <class C, class T, class A>
std::basic_ostringstream<C, T, A>& operator<<(std::basic_ostringstream<C, T, A>&, const HexKey&) = delete;
template <class C, class T, class A>
std::basic_stringstream<C, T, A>& operator<<(std::basic_stringstream<C, T, A>&, const HexKey&) = delete;

}  // namespace echo::foundation

template <>
struct std::hash<echo::foundation::HexKey> {
    std::size_t operator()(const echo::foundation::HexKey& key) const noexcept;
};
