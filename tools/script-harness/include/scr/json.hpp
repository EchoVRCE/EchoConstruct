#pragma once

// A minimal JSON reader for the harness. It exists because the lift spike's per-script fact files
// are JSON and the product module must not learn a transport format to read them: `LiftFacts` is
// the seam, this is one adapter behind it.
//
// Two properties it must have and a permissive reader would not:
//   * INTEGERS ARE EXACT TO 64 BITS, UNSIGNED. Stock constants exceed INT64_MAX -- a reader that
//     routes numbers through double or through a signed accumulator corrupts them silently, which
//     is the class of defect this whole lane exists to refuse.
//   * IT FAILS LOUDLY. Every malformed input, every overflow and every nesting past the depth limit
//     is an error with a byte offset, never a default value.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scr {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class JType : unsigned char { Null, Bool, Number, String, Array, Object };

class Json {
public:
    static constexpr u32 kNone = 0xFFFFFFFFu;

    // Takes the buffer by value and keeps it: string views this returns point into it.
    bool parse(std::string text, std::string& error);

    u32   root() const noexcept { return root_; }
    JType type(u32 i) const noexcept { return nodes_[i].type; }

    bool is_null(u32 i) const noexcept { return nodes_[i].type == JType::Null; }
    bool as_bool(u32 i) const noexcept { return nodes_[i].uval != 0; }

    // Exact. `ok` is set false when the node is not an integer that fits an unsigned 64-bit value.
    u64 as_u64(u32 i, bool& ok) const noexcept;
    double as_double(u32 i) const noexcept;

    std::string_view as_string(u32 i) const noexcept;

    u32 size(u32 i) const noexcept { return nodes_[i].count; }
    u32 at(u32 i, u32 k) const noexcept { return child_[nodes_[i].first + k]; }

    std::string_view key(u32 i, u32 k) const noexcept;
    u32 value_at(u32 i, u32 k) const noexcept { return member_[nodes_[i].first + k].value; }
    u32 find(u32 i, std::string_view name) const noexcept;

private:
    struct Node {
        JType  type{JType::Null};
        bool   is_int{};
        bool   negative{};
        u32    str_off{};
        u32    str_len{};
        u64    uval{};
        double dval{};
        u32    first{};
        u32    count{};
    };
    struct Member {
        u32 key_off{}, key_len{};
        u32 value{};
    };

    std::string         text_;
    std::string         strbuf_;
    std::vector<Node>   nodes_;
    std::vector<u32>    child_;
    std::vector<Member> member_;
    u32                 root_{kNone};
};

}  // namespace scr
