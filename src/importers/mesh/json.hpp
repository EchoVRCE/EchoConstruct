#pragma once

// A strict JSON reader, here because glTF's container is JSON and this tree carries no third-party
// dependency (third_party/pins.tsv holds one row and it is not a parser).
//
// ★ STRICT MEANS REFUSING, NOT REPAIRING. 07 §3's malformed-input rule -- "corrupt/truncated sources
//   produce Blocking diagnostics naming the file and the failure, never a partial silent import" --
//   is only true if the layer underneath refuses too. So there is no lenient mode, no trailing-comma
//   tolerance, no NaN literal and no recovery: `parse` returns false with a byte offset and a reason.
//
// ★ DEPTH IS BOUNDED BECAUSE THE PARSER IS RECURSIVE. A hostile or merely corrupt file of 100,000
//   open brackets would otherwise exhaust the host stack, which is a crash and not a diagnostic.

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace echo::importers::mesh::json {

class Value;

using Object = std::map<std::string, Value, std::less<>>;
using Array  = std::vector<Value>;

enum class Kind { Null, Bool, Number, String, Array, Object };

class Value {
public:
    Value() = default;
    explicit Value(bool b) : kind_(Kind::Bool), bool_(b) {}
    explicit Value(double n) : kind_(Kind::Number), number_(n) {}
    explicit Value(std::string s) : kind_(Kind::String), string_(std::move(s)) {}
    explicit Value(Array a) : kind_(Kind::Array), array_(std::move(a)) {}
    explicit Value(Object o) : kind_(Kind::Object), object_(std::move(o)) {}

    Kind kind() const noexcept { return kind_; }
    bool is_object() const noexcept { return kind_ == Kind::Object; }
    bool is_array() const noexcept { return kind_ == Kind::Array; }
    bool is_number() const noexcept { return kind_ == Kind::Number; }
    bool is_string() const noexcept { return kind_ == Kind::String; }

    // Every accessor below is total: a wrong-kind read yields the supplied fallback rather than
    // undefined behaviour, so a caller validates once at the point it can name the field.
    bool               as_bool(bool fallback) const noexcept;
    double             as_number(double fallback) const noexcept;
    std::string_view   as_string() const noexcept;
    const Array&       as_array() const noexcept;
    const Object&      as_object() const noexcept;

    // Object member lookup; null when absent or when this is not an object.
    const Value* find(std::string_view key) const noexcept;
    bool         has(std::string_view key) const noexcept { return find(key) != nullptr; }

private:
    Kind        kind_{Kind::Null};
    bool        bool_{};
    double      number_{};
    std::string string_;
    Array       array_;
    Object      object_;
};

// The nesting ceiling. glTF's own document is three levels deep in practice; 64 is far above any
// legitimate file and far below the stack this process has.
inline constexpr int kMaxDepth = 64;

struct ParseError {
    std::size_t offset{};
    std::string reason;
};

// Parses ONE complete JSON document. Trailing non-whitespace is an error, because a file that
// continues past its document is not the file the caller thinks it is.
bool parse(std::string_view text, Value& out, ParseError& err);

}  // namespace echo::importers::mesh::json
